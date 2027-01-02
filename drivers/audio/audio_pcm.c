/**
 * Novus OS - pure PCM / WAV helpers for the audio recorder.
 */
#include "audio_pcm.h"

static void audio_put_u16(UINT8 *p, UINT32 v) {
  p[0] = (UINT8)(v & 0xFFu);
  p[1] = (UINT8)((v >> 8) & 0xFFu);
}

static void audio_put_u32(UINT8 *p, UINT32 v) {
  p[0] = (UINT8)(v & 0xFFu);
  p[1] = (UINT8)((v >> 8) & 0xFFu);
  p[2] = (UINT8)((v >> 16) & 0xFFu);
  p[3] = (UINT8)((v >> 24) & 0xFFu);
}

static void audio_put_tag(UINT8 *p, const char *tag) {
  UINT32 i;

  for (i = 0u; i < 4u; i++) {
    p[i] = (UINT8)tag[i];
  }
}

UINT32 audio_pcm_wav_header(UINT8 out[AUDIO_WAV_HEADER_LEN],
                            UINT32 data_bytes) {
  UINT32 riff_size;

  if (out == 0 || data_bytes > 0xFFFFFFFFu - 36u) {
    return 0u;
  }
  riff_size = data_bytes + 36u;
  audio_put_tag(out + 0u, "RIFF");
  audio_put_u32(out + 4u, riff_size);
  audio_put_tag(out + 8u, "WAVE");
  audio_put_tag(out + 12u, "fmt ");
  audio_put_u32(out + 16u, 16u);                 /* PCM fmt chunk size */
  audio_put_u16(out + 20u, 1u);                  /* PCM */
  audio_put_u16(out + 22u, AUDIO_PCM_CHANNELS);
  audio_put_u32(out + 24u, AUDIO_PCM_RATE);
  audio_put_u32(out + 28u, AUDIO_PCM_BYTES_SEC); /* byte rate */
  audio_put_u16(out + 32u, AUDIO_PCM_BLOCK_ALIGN);
  audio_put_u16(out + 34u, AUDIO_PCM_BITS);
  audio_put_tag(out + 36u, "data");
  audio_put_u32(out + 40u, data_bytes);
  return AUDIO_WAV_HEADER_LEN;
}

/* Triangle wave of one period, -32767..32767, for the fallback source.
 * Integer-only so the hosted test and the kernel produce identical PCM. */
static INT32 audio_tri(UINT32 phase) {
  UINT32 t;

  if (phase < AUDIO_PCM_RATE / 2u) {
    t = phase * 4u;
  } else {
    t = (AUDIO_PCM_RATE - phase) * 4u;
  }
  return (INT32)(((UINT64)t * 65535u) / (AUDIO_PCM_RATE * 2u)) - 32767;
}

void audio_pcm_sim_fill(UINT8 *out, UINT32 frames, UINT64 start_frame) {
  UINT32 i;

  if (out == 0) {
    return;
  }
  for (i = 0u; i < frames; i++) {
    UINT64 n = start_frame + (UINT64)i;
    UINT32 p1 = (UINT32)((n * 440u) % AUDIO_PCM_RATE);
    UINT32 p2 = (UINT32)((n * 660u) % AUDIO_PCM_RATE);
    UINT32 p3 = (UINT32)((n * 2u) % AUDIO_PCM_RATE);
    INT32  t1 = audio_tri(p1);
    INT32  t2 = audio_tri(p2);
    INT32  env = 22000 + (audio_tri(p3) / 4); /* 13.4k .. 30.2k Q15 */
    INT32  mix = (t1 * 14000) / 32767 + (t2 * 5000) / 32767;
    INT32  v = (mix * env) / 32767;
    UINT16 u;

    if (v > 32767) {
      v = 32767;
    } else if (v < -32768) {
      v = -32768;
    }
    u = (UINT16)(INT16)v;
    out[i * 2u] = (UINT8)(u & 0xFFu);
    out[i * 2u + 1u] = (UINT8)(u >> 8);
  }
}

UINT32 audio_pcm_peak_u16(const UINT8 *pcm, UINT32 bytes) {
  UINT32 i;
  UINT32 peak = 0u;

  if (pcm == 0) {
    return 0u;
  }
  for (i = 0u; i + 1u < bytes; i += 2u) {
    INT16  s = (INT16)((UINT16)pcm[i] | ((UINT16)pcm[i + 1u] << 8));
    INT32  a = (s < 0) ? -(INT32)s : (INT32)s;
    UINT32 ua = (UINT32)a;

    if (ua > peak) {
      peak = ua;
    }
  }
  return peak;
}

UINT32 audio_pcm_level_percent(UINT32 peak) {
  UINT32 v;

  if (peak >= 32768u) {
    return 100u;
  }
  v = (peak * 100u + 32767u) / 32768u;
  return v > 100u ? 100u : v;
}

void audio_pcm_cyclic_read(const UINT8 *ring, UINT32 ring_size,
                           UINT32 start, UINT8 *out, UINT32 len) {
  UINT32 done = 0u;
  UINT32 pos;

  if (ring == 0 || out == 0 || ring_size == 0u) {
    return;
  }
  pos = start % ring_size;
  while (done < len) {
    UINT32 chunk = ring_size - pos;

    if (chunk > len - done) {
      chunk = len - done;
    }
    {
      UINT32 i;

      for (i = 0u; i < chunk; i++) {
        out[done + i] = ring[pos + i];
      }
    }
    done += chunk;
    pos += chunk;
    if (pos >= ring_size) {
      pos = 0u;
    }
  }
}
