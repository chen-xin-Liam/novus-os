/* TGA (Truevision Targa) decoder: uncompressed and RLE true-colour,
 * grayscale and palette images, both origins and horizontal flip.
 * Streams one source row at a time through a small row buffer so a 4096-wide
 * RLE image cannot exhaust the viewer scratch bank. */

static int imgview_is_tga(const UINT8 *file, UINT32 len) {
  if (file == NULL || len < 18u) return 0;
  if (file[1] > 1u) return 0;
  if (!(file[2] == 1u || file[2] == 2u || file[2] == 3u ||
        file[2] == 9u || file[2] == 10u || file[2] == 11u)) return 0;
  {
    UINT32 w = (UINT32)file[12] | ((UINT32)file[13] << 8);
    UINT32 h = (UINT32)file[14] | ((UINT32)file[15] << 8);
    UINT32 depth = file[16];
    if (w == 0u || h == 0u || w > 4096u || h > 4096u) return 0;
    if (!(depth == 8u || depth == 15u || depth == 16u || depth == 24u ||
          depth == 32u)) return 0;
    if ((file[2] == 1u || file[2] == 9u) && file[1] != 1u) return 0;
    if ((file[2] == 2u || file[2] == 3u || file[2] == 10u ||
         file[2] == 11u) && file[1] != 0u) return 0;
  }
  return 1;
}

typedef struct {
  const UINT8 *file;
  UINT32 len;
  UINT32 pos;
  UINT32 depth;
  UINT32 cmap_first;
  UINT32 cmap_n;
  UINT32 cmap_depth;
  const UINT8 *cmap;
  UINT32 rle;
  UINT32 rle_left;
  UINT8 rle_pack[4];
  int rle_have;
  int rle_repeat;
} tga_in;

static int tga_byte(tga_in *in, UINT8 *out) {
  if (in->pos >= in->len) return -1;
  *out = in->file[in->pos++];
  return 0;
}

static UINT32 tga16_to_rgb(UINT8 lo, UINT8 hi) {
  UINT32 v = (UINT32)lo | ((UINT32)hi << 8);
  UINT32 r = (v >> 10) & 31u;
  UINT32 g = (v >> 5) & 31u;
  UINT32 b = v & 31u;
  return (r * 255u / 31u) << 16 | (g * 255u / 31u) << 8 | (b * 255u / 31u);
}

static int tga_raw_pixel(tga_in *in, UINT32 *out) {
  UINT8 b[4];
  UINT32 n = (in->depth + 7u) / 8u;
  UINT32 i;

  for (i = 0; i < n; i++) {
    if (tga_byte(in, &b[i]) != 0) return -1;
  }
  if (in->depth == 8u) {
    *out = 0xFF000000u | ((UINT32)b[0] << 16) | ((UINT32)b[0] << 8) | b[0];
  } else if (in->depth == 15u || in->depth == 16u) {
    UINT32 c = tga16_to_rgb(b[0], b[1]);
    *out = 0xFF000000u | c;
  } else if (in->depth == 24u) {
    *out = 0xFF000000u | ((UINT32)b[2] << 16) | ((UINT32)b[1] << 8) | b[0];
  } else {
    *out = 0xFF000000u | ((UINT32)b[2] << 16) | ((UINT32)b[1] << 8) | b[0];
  }
  return 0;
}

static int tga_pixel(tga_in *in, UINT32 *out) {
  if (in->rle) {
    if (in->rle_left == 0u) {
      UINT8 h;
      if (tga_byte(in, &h) != 0) return -1;
      in->rle_left = (UINT32)(h & 0x7Fu) + 1u;
      in->rle_repeat = (h & 0x80u) ? 1 : 0;
      if (in->rle_repeat) {
        if (tga_raw_pixel(in, out) != 0) return -1;
        in->rle_have = 1;
      } else {
        in->rle_have = 0;
      }
    }
    in->rle_left--;
    if (in->rle_repeat) return 0;
    return tga_raw_pixel(in, out);
  }
  return tga_raw_pixel(in, out);
}

int imgview_tga_decode(const UINT8 *file, UINT32 len, UINT32 *pixels,
                       UINT32 pixel_cap, UINT32 dims[2]) {
  UINT32 idlen, cmap_n, cmap_depth, w, h, depth, desc, cw, ch;
  UINT32 pos, type, palette_entries = 0u, pal_bytes = 0u;
  const UINT8 *cmap = NULL;
  tga_in in;
  UINT32 *row;
  UINT32 fy, dy, dx;
  int top, flipx, is_gray, is_map;

  if (!imgview_is_tga(file, len)) return -1;
  idlen = file[0];
  type = file[2];
  cmap_n = (UINT32)file[5] | ((UINT32)file[6] << 8);
  cmap_depth = file[7];
  w = (UINT32)file[12] | ((UINT32)file[13] << 8);
  h = (UINT32)file[14] | ((UINT32)file[15] << 8);
  depth = file[16];
  desc = file[17];
  is_map = (type == 1u || type == 9u);
  is_gray = (type == 3u || type == 11u);
  top = (desc & 0x20u) != 0u;
  flipx = (desc & 0x10u) != 0u;
  if (is_map) {
    if (!(cmap_depth == 15u || cmap_depth == 16u || cmap_depth == 24u ||
          cmap_depth == 32u)) return -1;
    if (!(depth == 8u || depth == 16u)) return -1;
  } else if (!is_gray && !(depth == 15u || depth == 16u || depth == 24u ||
                           depth == 32u)) {
    return -1;
  }
  pos = 18u + idlen;
  if (pos > len) return -1;
  if (is_map) {
    pal_bytes = (cmap_depth + 7u) / 8u;
    if (cmap_n == 0u || cmap_n > 256u || cmap_n * pal_bytes > len - pos)
      return -1;
    cmap = file + pos;
    palette_entries = cmap_n;
    pos += cmap_n * pal_bytes;
  }
  if (imgview_fit_dims((int)w, (int)h, &cw, &ch) != 0) return -1;
  if (cw == 0u || ch == 0u || (UINT64)cw * (UINT64)ch > (UINT64)pixel_cap)
    return -1;
  row = jpeg_scratch_alloc((UINT64)w * sizeof(UINT32));
  if (row == NULL) return -1;

  memset(&in, 0, sizeof(in));
  in.file = file;
  in.len = len;
  in.pos = pos;
  in.depth = depth;
  in.cmap = cmap;
  in.cmap_depth = cmap_depth;
  in.cmap_n = palette_entries;
  in.rle = (type == 9u || type == 10u || type == 11u) ? 1u : 0u;

  for (fy = 0; fy < h; fy++) {
    UINT32 x;
    UINT32 ly;

    for (x = 0; x < w; x++) {
      UINT32 px;
      if (tga_pixel(&in, &px) != 0) return -1;
      if (is_map) {
        UINT32 idx = px & 0xFFu;
        const UINT8 *e;
        if (idx >= palette_entries) return -1;
        e = cmap + idx * pal_bytes;
        if (cmap_depth == 24u || cmap_depth == 32u) {
          px = 0xFF000000u | ((UINT32)e[2] << 16) | ((UINT32)e[1] << 8) | e[0];
        } else {
          px = 0xFF000000u | tga16_to_rgb(e[0], e[1]);
        }
      }
      row[flipx ? (w - 1u - x) : x] = px;
    }
    ly = top ? fy : (h - 1u - fy);
    for (dy = (ly * ch + h - 1u) / h;
         dy < ch && (UINT64)dy * h / ch == ly; dy++) {
      for (dx = 0; dx < cw; dx++) {
        UINT32 sx = (UINT32)((UINT64)dx * w / cw);
        pixels[(UINT64)dy * cw + dx] = row[sx];
      }
    }
  }
  dims[0] = cw;
  dims[1] = ch;
  return 0;
}
