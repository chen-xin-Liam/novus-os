/* AVI (RIFF) + raw MJPEG frame scanner for the built-in video player.
 *
 * MJPEG is the one video stream whose frames are ordinary JPEG images, so
 * the viewer already has the codec: decode each `00dc`/`00db` chunk (or each
 * SOI..EOI pair in a .mjpg file) at the recorded frame interval. Stores the
 * header geometry, frame count and frame delay; DIB/uncompressed AVI and
 * interleaved codecs are deliberately rejected rather than played as noise. */

typedef struct {
  UINT32 frames;
  UINT32 delay_ms;
  UINT32 width;
  UINT32 height;
  UINT32 movi_start;
  UINT32 movi_end;
  UINT32 micros;
} avi_info_t;

static UINT32 avi_le32(const UINT8 *p) {
  return (UINT32)p[0] | ((UINT32)p[1] << 8) | ((UINT32)p[2] << 16) |
         ((UINT32)p[3] << 24);
}

static int avi_fourcc_eq(const UINT8 *p, const char *s) {
  return p[0] == (UINT8)s[0] && p[1] == (UINT8)s[1] &&
         p[2] == (UINT8)s[2] && p[3] == (UINT8)s[3];
}

static int imgview_is_avi(const UINT8 *file, UINT32 len) {
  return file != NULL && len >= 12u && avi_fourcc_eq(file, "RIFF") &&
         avi_fourcc_eq(file + 8u, "AVI ");
}

/* `info` starts zeroed; `seen_strl` is local to a header scan. */
static int avi_scan_video(const UINT8 *file, UINT32 start, UINT32 end,
                          UINT32 wanted, UINT32 *count, UINT32 *off,
                          UINT32 *flen) {
  UINT32 pos = start;

  while (pos + 8u <= end) {
    const UINT8 *id = file + pos;
    UINT32 sz = avi_le32(file + pos + 4u);
    UINT32 data = pos + 8u;
    if (sz > end - data) break;
    if (avi_fourcc_eq(id, "LIST") && sz >= 4u) {
      UINT32 lstart = data + 4u;
      UINT32 lend = data + sz;
      if (avi_fourcc_eq(file + data, "rec ")) {
        if (avi_scan_video(file, lstart, lend, wanted, count, off, flen) != 0)
          return 1;
      }
    } else if (id[2] == 'd' && (id[3] == 'c' || id[3] == 'b')) {
      if (*count == wanted) {
        *off = data;
        *flen = sz;
        return 1;
      }
      (*count)++;
    }
    pos = data + sz + (sz & 1u);
  }
  return 0;
}

static int avi_scan_movi_count(const UINT8 *file, UINT32 start, UINT32 end,
                               UINT32 *count, UINT32 *first_off,
                               UINT32 *first_len) {
  UINT32 pos = start;

  while (pos + 8u <= end) {
    const UINT8 *id = file + pos;
    UINT32 sz = avi_le32(file + pos + 4u);
    UINT32 data = pos + 8u;
    if (sz > end - data) break;
    if (avi_fourcc_eq(id, "LIST") && sz >= 4u &&
        avi_fourcc_eq(file + data, "rec ")) {
      if (avi_scan_movi_count(file, data + 4u, data + sz, count, first_off,
                              first_len) != 0)
        return -1;
    } else if (id[2] == 'd' && (id[3] == 'c' || id[3] == 'b')) {
      if (*count == 0u) {
        *first_off = data;
        *first_len = sz;
      }
      (*count)++;
    }
    pos = data + sz + (sz & 1u);
  }
  return 0;
}

static int avi_scan_strl(const UINT8 *file, UINT32 start, UINT32 end,
                         int *found_video, int *mjpeg, UINT32 *width,
                         UINT32 *height) {
  UINT32 pos = start;
  int is_video = 0;
  UINT32 sw = 0u, sh = 0u;

  while (pos + 8u <= end) {
    const UINT8 *id = file + pos;
    UINT32 sz = avi_le32(file + pos + 4u);
    UINT32 data = pos + 8u;
    if (sz > end - data) break;
    if (avi_fourcc_eq(id, "strh") && sz >= 8u) {
      is_video = avi_fourcc_eq(file + data, "vids");
      if (is_video) {
        *found_video = 1;
        if (avi_fourcc_eq(file + data + 4u, "MJPG") ||
            avi_fourcc_eq(file + data + 4u, "mjpg") ||
            avi_fourcc_eq(file + data + 4u, "JPEG") ||
            avi_fourcc_eq(file + data + 4u, "jpeg") ||
            avi_fourcc_eq(file + data + 4u, "MJPA")) {
          *mjpeg = 1;
        }
      }
    } else if (avi_fourcc_eq(id, "strf") && is_video && sz >= 20u) {
      sw = avi_le32(file + data + 4u);
      sh = avi_le32(file + data + 8u);
      if (avi_fourcc_eq(file + data + 16u, "MJPG") ||
          avi_fourcc_eq(file + data + 16u, "mjpg") ||
          avi_fourcc_eq(file + data + 16u, "JPEG") ||
          avi_fourcc_eq(file + data + 16u, "jpeg")) {
        *mjpeg = 1;
      }
    }
    pos = data + sz + (sz & 1u);
  }
  if (sw != 0u && sh != 0u) {
    *width = sw;
    *height = sh;
  }
  return 0;
}

static int avi_scan_hdrl(const UINT8 *file, UINT32 start, UINT32 end,
                         avi_info_t *info, int *found_video, int *mjpeg) {
  UINT32 pos = start;

  while (pos + 8u <= end) {
    const UINT8 *id = file + pos;
    UINT32 sz = avi_le32(file + pos + 4u);
    UINT32 data = pos + 8u;
    if (sz > end - data) break;
    if (avi_fourcc_eq(id, "avih") && sz >= 40u) {
      info->micros = avi_le32(file + data);
      info->width = avi_le32(file + data + 32u);
      info->height = avi_le32(file + data + 36u);
    } else if (avi_fourcc_eq(id, "LIST") && sz >= 4u &&
               avi_fourcc_eq(file + data, "strl")) {
      if (avi_scan_strl(file, data + 4u, data + sz, found_video, mjpeg,
                        &info->width, &info->height) != 0)
        return -1;
    }
    pos = data + sz + (sz & 1u);
  }
  return 0;
}

static int imgview_avi_parse(const UINT8 *file, UINT32 len, avi_info_t *info) {
  UINT32 pos = 12u;
  int found_video = 0, mjpeg = 0;
  UINT32 first_off = 0u, first_len = 0u;

  memset(info, 0, sizeof(*info));
  info->movi_start = 0u;
  info->movi_end = 0u;
  while (pos + 8u <= len) {
    const UINT8 *id = file + pos;
    UINT32 sz = avi_le32(file + pos + 4u);
    UINT32 data = pos + 8u;
    if (sz > len - data) break;
    if (avi_fourcc_eq(id, "LIST") && sz >= 4u) {
      if (avi_fourcc_eq(file + data, "hdrl")) {
        if (avi_scan_hdrl(file, data + 4u, data + sz, info, &found_video,
                          &mjpeg) != 0) return -1;
      } else if (avi_fourcc_eq(file + data, "movi")) {
        info->movi_start = data + 4u;
        info->movi_end = data + sz;
        break;
      }
    }
    pos = data + sz + (sz & 1u);
  }
  if (!found_video || info->movi_start == 0u ||
      info->movi_end <= info->movi_start) return -1;
  if (avi_scan_movi_count(file, info->movi_start, info->movi_end,
                          &info->frames, &first_off, &first_len) != 0)
    return -1;
  if (info->frames == 0u || first_len < 4u || first_off + first_len > len)
    return -1;
  if (file[first_off] == 0xFFu && file[first_off + 1u] == 0xD8u) mjpeg = 1;
  if (!mjpeg) return -1;
  info->delay_ms = info->micros / 1000u;
  if (info->delay_ms < 10u) info->delay_ms = 40u;
  if (info->delay_ms > 1000u) info->delay_ms = 1000u;
  if (info->width == 0u || info->height == 0u ||
      info->width > 4096u || info->height > 4096u) {
    /* Fall back to the JPEG frame's own dimensions only when needed. */
    return -1;
  }
  return 0;
}

static int imgview_avi_frame(const UINT8 *file, UINT32 len, UINT32 idx,
                             UINT32 *off, UINT32 *flen) {
  avi_info_t info;
  UINT32 count = 0u;

  if (imgview_avi_parse(file, len, &info) != 0) return -1;
  if (avi_scan_video(file, info.movi_start, info.movi_end, idx, &count, off,
                     flen) == 0) return -1;
  if (*off >= len || *flen > len - *off) return -1;
  return 0;
}

/* ---- raw MJPEG: concatenated SOI..EOI frames ------------------------- */

static UINT32 mjpeg_next_end(const UINT8 *file, UINT32 len, UINT32 start) {
  UINT32 i = start + 2u;

  while (i + 1u < len) {
    if (file[i] == 0xFFu) {
      if (file[i + 1u] == 0xD9u) return i + 2u;
      if (file[i + 1u] == 0xD8u) return 0u; /* nested/corrupt: stop */
    }
    i++;
  }
  return 0u;
}

static int imgview_mjpeg_scan(const UINT8 *file, UINT32 len, UINT32 *count,
                              UINT32 *first_off, UINT32 *first_len) {
  UINT32 pos = 0u, n = 0u;

  while (pos + 1u < len) {
    if (file[pos] == 0xFFu && file[pos + 1u] == 0xD8u) {
      UINT32 end = mjpeg_next_end(file, len, pos);
      if (end == 0u) return -1;
      if (n == 0u) {
        *first_off = pos;
        *first_len = end - pos;
      }
      n++;
      pos = end;
    } else {
      pos++;
    }
  }
  if (n == 0u) return -1;
  *count = n;
  return 0;
}

static int imgview_mjpeg_raw_frame(const UINT8 *file, UINT32 len, UINT32 idx,
                                   UINT32 *off, UINT32 *flen) {
  UINT32 pos = 0u, n = 0u;

  while (pos + 1u < len) {
    if (file[pos] == 0xFFu && file[pos + 1u] == 0xD8u) {
      UINT32 end = mjpeg_next_end(file, len, pos);
      if (end == 0u) return -1;
      if (n == idx) {
        *off = pos;
        *flen = end - pos;
        return 0;
      }
      n++;
      pos = end;
    } else {
      pos++;
    }
  }
  return -1;
}
