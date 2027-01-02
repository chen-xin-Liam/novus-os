#ifndef NOVUS_HDA_H
#define NOVUS_HDA_H

/* Intel HD Audio: controller discovery, one playback stream and one
 * microphone capture stream. The driver is deliberately small - it answers
 * two questions the boot log could never answer before: is there an HDA
 * controller on this machine, and does a stream descriptor actually move PCM
 * through DMA. Capture additionally routes the first input-capable pin to the
 * first ADC converter; the host cannot test real codec topologies, so a
 * missing input path is reported instead of being faked here. */

#ifndef NOVUS_HDA_SELFTEST
#define NOVUS_HDA_SELFTEST 0
#endif

/* Probe the controller, reset it, and read the codec's own node tree.
 * Returns 0 when a codec answered STATESTS. */
int hda_init(void);

/* One 440 Hz tone through the first output stream. 0 when the DMA pointer
 * advanced and the stream was stopped cleanly. */
int hda_selftest(void);

/* 1 when a codec answered the hardware probe. */
int hda_ready(void);

/* ---- microphone capture ---- */

typedef struct {
  UINT8 available;       /* 1 when controller + ADC + input pin were found */
  UINT8 input_streams;   /* GCAP.ISS (bits 11:8) */
  UINT8 adc_nid;         /* audio-input converter node id */
  UINT8 mic_pin;         /* chosen input-capable pin node id */
  UINT8 routed;          /* 1 when a connection select to the pin was found */
  UINT8 reserved[3];
} hda_rec_info_t;

/* Fill a snapshot of the capture topology discovered by hda_init(). */
void hda_rec_info(hda_rec_info_t *out);

/* 1 when hda_init() found a usable input path. */
int hda_rec_available(void);

/* Start the input stream descriptor (mono 48 kHz / 16-bit, tag 2).
 * Returns 0 when the DMA pointer advanced, -1 otherwise. */
int hda_rec_start(void);

/* Copy available captured PCM bytes without blocking. Returns the number of
 * bytes copied (always even) or 0 when no new samples are ready. */
UINT32 hda_rec_read(UINT8 *out, UINT32 max_bytes);

/* Stop the input stream (keeps the allocated DMA pages for the next start). */
int hda_rec_stop(void);

#endif /* NOVUS_HDA_H */
