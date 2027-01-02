#ifndef NOVUS_HDA_H
#define NOVUS_HDA_H

/* Intel HD Audio: controller discovery plus playback streams. The probe side
 * is deliberately small; the streaming API feeds the first output stream
 * descriptor with a ring of 8 x 4 KiB BDL pages (48 kHz / 16-bit / stereo)
 * and never blocks the caller. Apps stream PCM through SYS_AUDIO. */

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

/* Open the playback ring (starts with silence lead). Returns 0 or -1 when
 * there is no initialized controller/codec. */
int hda_stream_open(void);

/* Stop the stream and release its RUN state (pages stay cached for reuse). */
void hda_stream_close(void);

/* Queue interleaved 48 kHz / 16-bit / stereo PCM into the ring. Returns the
 * number of bytes accepted (0 when the ring is full or closed); never sleeps,
 * so the UI loop stays responsive. */
unsigned int hda_stream_write(const void *buf, unsigned int bytes);

/* Approximate bytes queued ahead of the hardware read pointer. */
unsigned int hda_stream_buffered(void);

/* Ring capacity and the largest useful queue depth before writes stall. */
unsigned int hda_stream_capacity(void);

/* Number of writes that observed an empty ring (diagnostics). */
unsigned int hda_stream_underruns(void);

/* Total PCM bytes accepted since the last open. */
unsigned long long hda_stream_bytes(void);

int hda_stream_active(void);
int hda_stream_paused(void);
void hda_stream_pause(int paused);

/* SYS_AUDIO op 4 status layout shared with apps/src/sys.rs::AudioStatus. */
typedef struct {
  unsigned int ready;
  unsigned int active;
  unsigned int paused;
  unsigned int buffered;
  unsigned int capacity;
  unsigned int underruns;
  unsigned long long bytes_written;
  unsigned int device;
  unsigned int reserved;
} user_audio_status_t;

#endif /* NOVUS_HDA_H */
