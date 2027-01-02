/* Host regression test for apps/player_codecs.c: exercises the vendored
 * minimp3 (MPEG Layer III) and dr_flac decoders through the exact wrapper
 * API the ring-3 player app uses. Fixtures live in scripts/fixtures/player.
 * Build and run: scripts/player-selftest.sh
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>

#include "../apps/player_codecs.c"

static uint8_t *read_file(const char *path, uint32_t *out_len) {
    FILE *f = fopen(path, "rb");
    long sz;
    uint8_t *buf;
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0) { fclose(f); return NULL; }
    buf = (uint8_t *)malloc((size_t)sz);
    if (!buf) { fclose(f); return NULL; }
    if (fread(buf, 1, (size_t)sz, f) != (size_t)sz) { fclose(f); free(buf); return NULL; }
    fclose(f);
    *out_len = (uint32_t)sz;
    return buf;
}

int main(int argc, char **argv) {
    const char *dir = argc > 1 ? argv[1] : "scripts/fixtures/player";
    char path[512];
    uint8_t *arena = (uint8_t *)malloc(512u * 1024u);
    uint8_t *mp3, *ref, *flac;
    uint32_t mp3_len = 0, ref_len = 0, flac_len = 0;
    int checks = 0, bad = 0;
#define CHECK(cond, name) do { checks++; if (!(cond)) { bad++; printf("FAIL %s\n", name); } } while (0)

    player_codec_set_arena(arena, 512u * 1024u);

    /* ---- FLAC fixture: two constant frames of 16 stereo samples ---- */
    snprintf(path, sizeof(path), "%s/player-flac-const.flac", dir);
    flac = read_file(path, &flac_len);
    CHECK(flac != NULL, "flac fixture present");
    if (flac != NULL) {
        uint32_t rate = 0, ch = 0;
        uint64_t total = 0;
        int16_t pcm[64 * 2];
        int got;
        CHECK(player_flac_open(flac, flac_len, &rate, &ch, &total) == 0, "flac open");
        CHECK(rate == 48000 && ch == 2 && total == 32, "flac metadata");
        got = player_flac_read(pcm, 32);
        CHECK(got == 32, "flac read 32 frames");
        CHECK(pcm[0] == 1000 && pcm[1] == -1000, "flac frame0 first frame");
        CHECK(pcm[15 * 2] == 1000 && pcm[15 * 2 + 1] == -1000, "flac frame0 last frame");
        CHECK(pcm[16 * 2] == 2000 && pcm[16 * 2 + 1] == -2000, "flac frame1 first frame");
        CHECK(pcm[31 * 2] == 2000 && pcm[31 * 2 + 1] == -2000, "flac frame1 last frame");
        CHECK(player_flac_seek(16) == 0, "flac seek");
        got = player_flac_read(pcm, 4);
        CHECK(got == 4 && pcm[0] == 2000 && pcm[7] == -2000, "flac read after seek");
        got = player_flac_read(pcm, 16);
        CHECK(got == 12, "flac remainder after seek");
        got = player_flac_read(pcm, 8);
        CHECK(got == 0, "flac eof");
        player_flac_close();
        CHECK(player_flac_read(pcm, 4) == 0, "flac closed returns 0");
        CHECK(player_flac_open(flac, 10, &rate, &ch, &total) != 0, "flac rejects truncated");
    }

    /* ---- MP3 fixture (minimp3 vector, MPEG1 Layer III 128k 44.1k stereo) ---- */
    snprintf(path, sizeof(path), "%s/l3-hecommon.mp3", dir);
    mp3 = read_file(path, &mp3_len);
    snprintf(path, sizeof(path), "%s/l3-hecommon.pcm", dir);
    ref = read_file(path, &ref_len);
    CHECK(mp3 != NULL && ref != NULL, "mp3 fixtures present");
    if (mp3 != NULL && ref != NULL) {
        uint32_t rate = 0, ch = 0;
        uint64_t total = 0;
        int16_t *pcm = (int16_t *)malloc(1024u * 1024u);
        int got, total_got = 0, full_count = 0, expected_frames, i, mismatch = 0;
        CHECK(pcm != NULL, "mp3 pcm buffer");
        CHECK(player_mp3_open(mp3, mp3_len, &rate, &ch, &total) == 0, "mp3 open");
        CHECK(rate == 44100 && ch == 2, "mp3 metadata (44.1k stereo)");
        CHECK(total > 0, "mp3 duration estimate positive");
        memset(pcm, 0, 1024u * 1024u);
        while ((got = player_mp3_read(pcm + total_got * 2, 4096u)) > 0) {
            total_got += got;
            if (total_got > 120000) break;
        }
        expected_frames = (int)(ref_len / (2u * (uint32_t)ch));
        full_count = total_got;
        printf("mp3 total_got=%d expected=%d rate=%u ch=%u total_est=%llu ref_len=%u\n", total_got, expected_frames, rate, ch, (unsigned long long)total, ref_len);
        CHECK(total_got >= expected_frames && total_got <= expected_frames + 1152, "mp3 decoded frame count matches reference");
        CHECK(ref_len == (uint32_t)(expected_frames * ch * 2), "mp3 reference channel layout");
        {
            int maxdiff = 0, ndiff = 0;
            for (i = 0; i < expected_frames * 2 && i < total_got * 2; i++) {
                int16_t want = (int16_t)(ref[i * 2] | (ref[i * 2 + 1] << 8));
                int d = (int)pcm[i] - (int)want;
                if (d < 0) d = -d;
                if (d > maxdiff) maxdiff = d;
                if (d > 0) ndiff++;
            }
            printf("mp3 stats: maxdiff=%d ndiff=%d\n", maxdiff, ndiff);
            CHECK(maxdiff <= 1, "mp3 samples match reference within 1 LSB");
        }
        /* Seek back to zero and check the first 100 frames again. */
        CHECK(player_mp3_seek(0, &rate, &ch) == 0, "mp3 seek 0");
        memset(pcm, 0, 1024u * 1024u);
        got = player_mp3_read(pcm, 100u);
        CHECK(got == 100, "mp3 read after seek 0");
        mismatch = 0;
        for (i = 0; i < 200 && ch == 2; i++) {
            int16_t want = (int16_t)(ref[i * 2] | (ref[i * 2 + 1] << 8));
            int d = (int)pcm[i] - (int)want;
            if (d < 0) d = -d;
            if (d > 1) { mismatch++; break; }
        }
        CHECK(mismatch == 0, "mp3 seek 0 content matches");
        CHECK(player_mp3_seek(1000, &rate, &ch) == 0, "mp3 seek 1000");
        memset(pcm, 0, 1024u * 1024u);
        total_got = 0;
        while ((got = player_mp3_read(pcm + total_got * 2, 4096u)) > 0) {
            total_got += got;
            if (total_got > 120000) break;
        }
        CHECK(total_got == full_count - 1000, "mp3 remainder after seek");
        mismatch = 0;
        for (i = 0; i + 1000 < expected_frames && ch == 2; i++) {
            int j;
            for (j = 0; j < 2; j++) {
                int16_t want = (int16_t)(ref[(i + 1000) * 4 + j * 2] | (ref[(i + 1000) * 4 + j * 2 + 1] << 8));
                int d = (int)pcm[i * 2 + j] - (int)want;
                if (d < 0) d = -d;
                if (d > 1) { mismatch++; break; }
            }
            if (mismatch) break;
        }
        CHECK(mismatch == 0, "mp3 seek 1000 content matches");
        player_mp3_close();
        free(pcm);
    }

    printf("player-codec-selftest: %d checks, %d failed\n", checks, bad);
    free(flac);
    free(mp3);
    free(ref);
    free(arena);
    return bad ? 1 : 0;
}
