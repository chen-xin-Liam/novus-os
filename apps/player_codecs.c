/* Native player audio codecs: MP3 (minimp3, CC0) and FLAC (dr_flac, public
 * domain / MIT-0).  Both decoders are compiled into the player binary only;
 * the Rust side streams through these wrappers into its own resampler.
 *
 * The wrappers always output interleaved stereo 16-bit PCM at the source
 * sample rate, so mono files are duplicated and layouts wider than stereo
 * use the first two channels.  The FLAC decoder allocates from an arena the
 * application hands in with player_codec_set_arena(); there is no heap in
 * ring 3. */

#include <stdint.h>
#include <stddef.h>

#define MINIMP3_IMPLEMENTATION
#define MINIMP3_NO_SIMD
#include "third_party/minimp3.h"

#define DR_FLAC_IMPLEMENTATION
#define DR_FLAC_NO_STDIO
#define DR_FLAC_NO_OGG
#define DR_FLAC_NO_CRC
#define DR_FLAC_NO_SIMD
#define DRFLAC_ASSERT(x) ((void)0)
static void *player_arena_alloc(size_t sz);
#define DRFLAC_MALLOC(sz) player_arena_alloc((size_t)(sz))
#define DRFLAC_REALLOC(p, sz) player_arena_alloc((size_t)(sz))
#define DRFLAC_FREE(p) ((void)(p))
#define DRFLAC_COPY_MEMORY(dst, src, sz) memcpy((dst), (src), (sz))
#define DRFLAC_ZERO_MEMORY(p, sz) memset((p), 0, (sz))
#define DRFLAC_ZERO_OBJECT(p) memset((p), 0, sizeof(*(p)))
#include "third_party/dr_flac.h"

/* ---- shared arena (FLAC decoder object + decoded sample buffer) ---- */
static uint8_t *g_arena_base;
static uint32_t g_arena_cap;
static uint32_t g_arena_used;

void player_codec_set_arena(void *buf, uint32_t len) {
    g_arena_base = (uint8_t *)buf;
    g_arena_cap = len;
    g_arena_used = 0u;
}

static void *player_arena_alloc(size_t sz) {
    uint32_t at = (g_arena_used + 15u) & ~15u;
    uint8_t *p;

    if (g_arena_base == 0 || sz == 0u || sz > 0x7FFFFFFFu) {
        return 0;
    }
    if (at > g_arena_cap || (uint32_t)sz > g_arena_cap - at) {
        return 0;
    }
    p = g_arena_base + at;
    g_arena_used = at + (uint32_t)sz;
    memset(p, 0, sz);
    return p;
}

/* ---- MP3 ---- */
static mp3dec_t g_mp3;
static const uint8_t *g_mp3_src;
static uint32_t g_mp3_len;
static uint32_t g_mp3_pos;
static uint32_t g_mp3_rate;
static uint32_t g_mp3_channels;
static int g_mp3_active;
static int16_t g_mp3_raw[MINIMP3_MAX_SAMPLES_PER_FRAME];
/* Interleaved stereo output of the most recently decoded frame. */
static int16_t g_mp3_pcm[MINIMP3_MAX_SAMPLES_PER_FRAME];
static uint32_t g_mp3_pcm_frames;
static uint32_t g_mp3_pcm_pos;
static uint32_t g_mp3_last_kbps;

/* Decode the next frame with samples; skip non-frame bytes until one is
 * found. Returns 1 and fills g_mp3_pcm when a frame decoded. */
static int mp3_decode_one(void) {
    while (g_mp3_pos + 4u <= g_mp3_len) {
        mp3dec_frame_info_t info;
        int samples;
        int ch;
        int i;

        samples = mp3dec_decode_frame(&g_mp3, g_mp3_src + g_mp3_pos,
                                      (int)(g_mp3_len - g_mp3_pos),
                                      g_mp3_raw, &info);
        if (info.frame_bytes <= 0) {
            break;
        }
        g_mp3_pos += (uint32_t)info.frame_bytes;
        if (samples <= 0) {
            continue;
        }
        ch = info.channels >= 2 ? 2 : 1;
        g_mp3_rate = (uint32_t)info.hz;
        g_mp3_channels = (uint32_t)ch;
        g_mp3_last_kbps = (uint32_t)info.bitrate_kbps;
        for (i = 0; i < samples; i++) {
            int16_t l = g_mp3_raw[i * ch];
            int16_t r = ch >= 2 ? g_mp3_raw[i * ch + 1] : l;
            g_mp3_pcm[i * 2] = l;
            g_mp3_pcm[i * 2 + 1] = r;
        }
        g_mp3_pcm_frames = (uint32_t)samples;
        g_mp3_pcm_pos = 0u;
        return 1;
    }
    return 0;
}

void player_mp3_close(void) {
    g_mp3_active = 0;
    g_mp3_pcm_frames = 0u;
    g_mp3_pcm_pos = 0u;
}

int player_mp3_open(const uint8_t *data, uint32_t len, uint32_t *rate,
                    uint32_t *channels, uint64_t *total_frames) {
    player_mp3_close();
    if (data == 0 || len < 4u) {
        return -1;
    }
    g_mp3_src = data;
    g_mp3_len = len;
    g_mp3_pos = 0u;
    g_mp3_rate = 0u;
    g_mp3_channels = 0u;
    g_mp3_last_kbps = 0u;
    mp3dec_init(&g_mp3);
    if (!mp3_decode_one()) {
        return -1;
    }
    g_mp3_active = 1;
    if (rate != 0) {
        *rate = g_mp3_rate;
    }
    if (channels != 0) {
        *channels = g_mp3_channels;
    }
    if (total_frames != 0) {
        uint64_t est = 0;
        if (g_mp3_rate != 0u && g_mp3_last_kbps != 0u && g_mp3_len > g_mp3_pos) {
            est = ((uint64_t)(g_mp3_len - g_mp3_pos) * 8u * (uint64_t)g_mp3_rate) /
                  ((uint64_t)g_mp3_last_kbps * 1000u);
            est += g_mp3_pcm_frames;
        }
        *total_frames = est;
    }
    return 0;
}

int player_mp3_read(int16_t *out_stereo, uint32_t max_frames) {
    uint32_t produced = 0u;

    if (!g_mp3_active || out_stereo == 0) {
        return 0;
    }
    while (produced < max_frames) {
        uint32_t avail;
        uint32_t take;
        uint32_t i;

        if (g_mp3_pcm_pos >= g_mp3_pcm_frames) {
            if (!mp3_decode_one()) {
                break;
            }
        }
        avail = g_mp3_pcm_frames - g_mp3_pcm_pos;
        take = max_frames - produced;
        if (take > avail) {
            take = avail;
        }
        for (i = 0; i < take; i++) {
            out_stereo[(produced + i) * 2] = g_mp3_pcm[(g_mp3_pcm_pos + i) * 2];
            out_stereo[(produced + i) * 2 + 1] = g_mp3_pcm[(g_mp3_pcm_pos + i) * 2 + 1];
        }
        g_mp3_pcm_pos += take;
        produced += take;
    }
    return (int)produced;
}

int player_mp3_seek(uint64_t target_frame, uint32_t *rate, uint32_t *channels) {
    uint64_t got = 0;

    if (!g_mp3_active) {
        return -1;
    }
    mp3dec_init(&g_mp3);
    g_mp3_pos = 0u;
    g_mp3_pcm_frames = 0u;
    g_mp3_pcm_pos = 0u;
    while (got < target_frame) {
        if (g_mp3_pcm_pos >= g_mp3_pcm_frames) {
            if (!mp3_decode_one()) {
                /* end of stream: leave at EOF */
                g_mp3_pcm_pos = g_mp3_pcm_frames;
                return -1;
            }
        }
        {
            uint64_t avail = (uint64_t)(g_mp3_pcm_frames - g_mp3_pcm_pos);
            uint64_t need = target_frame - got;
            if (need < avail) {
                g_mp3_pcm_pos += (uint32_t)need;
                got = target_frame;
            } else {
                got += avail;
                g_mp3_pcm_pos = g_mp3_pcm_frames;
            }
        }
    }
    if (rate != 0 && g_mp3_rate != 0u) *rate = g_mp3_rate;
    if (channels != 0 && g_mp3_channels != 0u) *channels = g_mp3_channels;
    return 0;
}

/* ---- FLAC ---- */
static drflac *g_flac;
static uint32_t g_flac_channels;
static int16_t g_flac_tmp[1024 * 8];

static void *flac_cb_malloc(size_t sz, void *user) {
    (void)user;
    return player_arena_alloc(sz);
}

static void flac_cb_free(void *p, void *user) {
    (void)p;
    (void)user;
}

void player_flac_close(void) {
    if (g_flac != 0) {
        drflac_close(g_flac);
        g_flac = 0;
    }
    g_flac_channels = 0u;
}

int player_flac_open(const uint8_t *data, uint32_t len, uint32_t *rate,
                     uint32_t *channels, uint64_t *total_frames) {
    drflac_allocation_callbacks cb;

    player_flac_close();
    if (data == 0 || len < 4u || g_arena_base == 0) {
        return -1;
    }
    g_arena_used = 0u;
    cb.pUserData = 0;
    cb.onMalloc = flac_cb_malloc;
    cb.onRealloc = 0;
    cb.onFree = flac_cb_free;
    g_flac = drflac_open_memory(data, (size_t)len, &cb);
    if (g_flac == 0) {
        return -1;
    }
    g_flac_channels = (uint32_t)g_flac->channels;
    if (rate != 0) {
        *rate = (uint32_t)g_flac->sampleRate;
    }
    if (channels != 0) {
        *channels = (uint32_t)g_flac->channels;
    }
    if (total_frames != 0) {
        *total_frames = (uint64_t)g_flac->totalPCMFrameCount;
    }
    return 0;
}

int player_flac_read(int16_t *out_stereo, uint32_t max_frames) {
    uint32_t produced = 0u;

    if (g_flac == 0 || out_stereo == 0) {
        return 0;
    }
    while (produced < max_frames) {
        drflac_uint64 want = max_frames - produced;
        drflac_uint64 got;
        uint32_t ch = g_flac_channels;
        uint32_t i;

        if (want > 1024u) {
            want = 1024u;
        }
        got = drflac_read_pcm_frames_s16(g_flac, want, g_flac_tmp);
        if (got == 0u) {
            break;
        }
        for (i = 0; i < (uint32_t)got; i++) {
            int16_t l = g_flac_tmp[i * ch];
            int16_t r = ch >= 2u ? g_flac_tmp[i * ch + 1] : l;
            out_stereo[(produced + i) * 2] = l;
            out_stereo[(produced + i) * 2 + 1] = r;
        }
        produced += (uint32_t)got;
    }
    return (int)produced;
}

int player_flac_seek(uint64_t frame) {
    if (g_flac == 0) {
        return -1;
    }
    return drflac_seek_to_pcm_frame(g_flac, (drflac_uint64)frame) ? 0 : -1;
}
