#include <stdio.h>
#include <string.h>

#include "../drivers/audio/audio_pcm.h"

static int checks;
static int failures;

#define CHECK(c) do { \
  checks++; \
  if (!(c)) { \
    printf("FAIL line %d: %s\n", __LINE__, #c); \
    failures++; \
  } \
} while (0)

static UINT32 rd_u16(const UINT8 *p) {
  return (UINT32)p[0] | ((UINT32)p[1] << 8);
}

static UINT32 rd_u32(const UINT8 *p) {
  return (UINT32)p[0] | ((UINT32)p[1] << 8) |
         ((UINT32)p[2] << 16) | ((UINT32)p[3] << 24);
}

int main(void) {
  UINT8 hdr[AUDIO_WAV_HEADER_LEN];
  UINT8 pcm[8];
  UINT8 sim_a[960 * 2];
  UINT8 sim_b[960 * 2];
  UINT8 sim_c[960 * 2];
  UINT8 ring[10];
  UINT8 out[8];
  UINT32 i;
  UINT32 peak;
  UINT32 nz = 0;

  CHECK(AUDIO_PCM_RATE == 48000u);
  CHECK(AUDIO_PCM_CHANNELS == 1u);
  CHECK(AUDIO_PCM_BITS == 16u);
  CHECK(AUDIO_PCM_BYTES_SEC == 96000u);

  /* WAV header fields and overflow guard. */
  memset(hdr, 0xAA, sizeof(hdr));
  CHECK(audio_pcm_wav_header(hdr, 96000u) == 44u);
  CHECK(memcmp(hdr, "RIFF", 4) == 0);
  CHECK(rd_u32(hdr + 4) == 96036u);
  CHECK(memcmp(hdr + 8, "WAVE", 4) == 0);
  CHECK(memcmp(hdr + 12, "fmt ", 4) == 0);
  CHECK(rd_u32(hdr + 16) == 16u);
  CHECK(rd_u16(hdr + 20) == 1u);
  CHECK(rd_u16(hdr + 22) == 1u);
  CHECK(rd_u32(hdr + 24) == 48000u);
  CHECK(rd_u32(hdr + 28) == 96000u);
  CHECK(rd_u16(hdr + 32) == 2u);
  CHECK(rd_u16(hdr + 34) == 16u);
  CHECK(memcmp(hdr + 36, "data", 4) == 0);
  CHECK(rd_u32(hdr + 40) == 96000u);
  CHECK(audio_pcm_wav_header(hdr, 0u) == 44u && rd_u32(hdr + 40) == 0u);
  CHECK(audio_pcm_wav_header(hdr, 0xFFFFFFFFu) == 0u);
  CHECK(audio_pcm_wav_header(NULL, 0u) == 0u);

  /* Peak, level and odd-length safety. */
  memset(pcm, 0, sizeof(pcm));
  CHECK(audio_pcm_peak_u16(pcm, sizeof(pcm)) == 0u);
  CHECK(audio_pcm_level_percent(0u) == 0u);
  pcm[0] = 0xFF; pcm[1] = 0x7F; /* 32767 */
  CHECK(audio_pcm_peak_u16(pcm, 2u) == 32767u);
  CHECK(audio_pcm_level_percent(32767u) == 100u);
  pcm[0] = 0x00; pcm[1] = 0x80; /* -32768 */
  CHECK(audio_pcm_peak_u16(pcm, 2u) == 32768u);
  CHECK(audio_pcm_level_percent(32768u) == 100u);
  CHECK(audio_pcm_level_percent(16384u) == 50u);
  pcm[0] = 0x01; pcm[1] = 0x00; pcm[2] = 0xFF; /* odd byte ignored */
  CHECK(audio_pcm_peak_u16(pcm, 3u) == 1u);
  CHECK(audio_pcm_peak_u16(NULL, 4u) == 0u);
  CHECK(audio_pcm_peak_u16(pcm, 1u) == 0u);

  /* Deterministic fallback source: seamless continuation and nonzero. */
  memset(sim_a, 0, sizeof(sim_a));
  memset(sim_b, 0, sizeof(sim_b));
  memset(sim_c, 0, sizeof(sim_c));
  audio_pcm_sim_fill(sim_a, 960u, 0u);
  audio_pcm_sim_fill(sim_b, 480u, 0u);
  audio_pcm_sim_fill(sim_b + 480u * 2u, 480u, 480u);
  audio_pcm_sim_fill(sim_c, 960u, 0u);
  CHECK(memcmp(sim_a, sim_b, sizeof(sim_a)) == 0);
  CHECK(memcmp(sim_a, sim_c, sizeof(sim_a)) == 0);
  peak = audio_pcm_peak_u16(sim_a, sizeof(sim_a));
  CHECK(peak > 1000u && peak <= 32768u);
  for (i = 0; i < sizeof(sim_a); i++) {
    if (sim_a[i] != 0u) {
      nz++;
    }
  }
  CHECK(nz > 100u);
  /* Different starting frame gives a different phase. */
  audio_pcm_sim_fill(sim_c, 960u, 12345u);
  CHECK(memcmp(sim_a, sim_c, sizeof(sim_a)) != 0);
  audio_pcm_sim_fill(NULL, 10u, 0u); /* must be a no-op */

  /* Cyclic DMA buffer copy across the wrap point. */
  for (i = 0; i < sizeof(ring); i++) {
    ring[i] = (UINT8)(0x10u + i);
  }
  memset(out, 0, sizeof(out));
  audio_pcm_cyclic_read(ring, 10u, 8u, out, 5u);
  CHECK(out[0] == 0x18u && out[1] == 0x19u && out[2] == 0x10u &&
        out[3] == 0x11u && out[4] == 0x12u);
  memset(out, 0, sizeof(out));
  audio_pcm_cyclic_read(ring, 10u, 11u, out, 4u); /* start wraps modulo size */
  CHECK(out[0] == 0x11u && out[1] == 0x12u && out[2] == 0x13u && out[3] == 0x14u);
  memset(out, 0xFF, sizeof(out));
  audio_pcm_cyclic_read(ring, 0u, 0u, out, 4u);
  CHECK(out[0] == 0xFFu);
  audio_pcm_cyclic_read(NULL, 10u, 0u, out, 4u);
  CHECK(out[0] == 0xFFu);

  printf("audio-pcm-selftest: %d checks, %d failures\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
