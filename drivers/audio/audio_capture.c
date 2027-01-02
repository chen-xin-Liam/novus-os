/**
 * Novus OS - microphone capture session (HDA input with honest simulation
 * fallback). See audio_capture.h.
 */
#include "audio_capture.h"
#include "audio_pcm.h"
#include "hda.h"
#include "clock.h"
#include "kernel.h"

static UINT8  g_running;
static UINT8  g_backend;
static UINT64 g_start_ns;
static UINT64 g_frames;
static UINT64 g_bytes;
static UINT32 g_level;

void audio_capture_info(audio_capture_info_t *out) {
  hda_rec_info_t hri;

  if (out == 0) {
    return;
  }
  memset(out, 0, sizeof(*out));
  hda_rec_info(&hri);
  out->size = (UINT32)sizeof(*out);
  out->ready = hri.available;
  out->running = g_running;
  out->backend = g_backend;
  out->input_streams = hri.input_streams;
  out->adc_nid = hri.adc_nid;
  out->mic_pin = hri.mic_pin;
  out->routed = hri.routed;
  out->sample_rate = AUDIO_PCM_RATE;
  out->channels = AUDIO_PCM_CHANNELS;
  out->bits = AUDIO_PCM_BITS;
  out->level = g_level;
  out->bytes = g_bytes;
}

int audio_capture_start(UINT32 flags) {
  if (g_running != 0u) {
    (void)audio_capture_stop();
  }
  g_start_ns = clock_monotonic_ns();
  g_frames = 0u;
  g_bytes = 0u;
  g_level = 0u;
  g_backend = AUDIO_BACKEND_SIM;
  if ((flags & AUDIO_START_FORCE_SIM) == 0u && hda_rec_start() == 0) {
    g_backend = AUDIO_BACKEND_HDA;
  }
  g_running = 1u;
  kputs("[AUDIO] capture start backend=");
  kputs(g_backend == AUDIO_BACKEND_HDA ? "hda" : "simulated");
  kputs("\n");
  return 0;
}

int audio_capture_stop(void) {
  if (g_backend == AUDIO_BACKEND_HDA) {
    (void)hda_rec_stop();
  }
  g_running = 0u;
  g_backend = AUDIO_BACKEND_NONE;
  return 0;
}

UINT32 audio_capture_read(UINT8 *out, UINT32 max_bytes) {
  UINT32 got = 0u;

  if (g_running == 0u || out == 0 || max_bytes < 2u) {
    return 0u;
  }
  max_bytes &= ~1u;
  if (g_backend == AUDIO_BACKEND_HDA) {
    got = hda_rec_read(out, max_bytes);
  } else {
    UINT64 now = clock_monotonic_ns();
    UINT64 elapsed;
    UINT64 target;
    UINT64 want;
    UINT64 max_frames = (UINT64)(max_bytes / 2u);

    if (now <= g_start_ns) {
      return 0u;
    }
    elapsed = now - g_start_ns;
    target = (elapsed / 1000000u) * 48u +
             ((elapsed % 1000000u) * 48u) / 1000000u;
    if (target <= g_frames) {
      return 0u;
    }
    want = target - g_frames;
    if (want > max_frames) {
      want = max_frames;
    }
    if (want == 0u) {
      return 0u;
    }
    audio_pcm_sim_fill(out, (UINT32)want, g_frames);
    g_frames += want;
    got = (UINT32)(want * 2u);
  }
  if (got > 0u) {
    g_bytes += (UINT64)got;
    g_level = audio_pcm_level_percent(audio_pcm_peak_u16(out, got));
  }
  return got;
}
