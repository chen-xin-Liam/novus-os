/* BMP decoder for the built-in image/video player.
 * Handles the BI_RGB and BI_BITFIELDS variants Windows tools actually emit:
 * 1/4/8-bit palette, 16-bit 555/565, 24-bit BGR and 32-bit BGRX, both
 * bottom-up and top-down, reading only the fitted output pixels. */

static UINT32 bmp_le32(const UINT8 *p) {
  return (UINT32)p[0] | ((UINT32)p[1] << 8) | ((UINT32)p[2] << 16) |
         ((UINT32)p[3] << 24);
}

static UINT32 bmp_le16(const UINT8 *p) {
  return (UINT32)p[0] | ((UINT32)p[1] << 8);
}

static int imgview_is_bmp(const UINT8 *file, UINT32 len) {
  return file != NULL && len >= 26u && file[0] == 'B' && file[1] == 'M';
}

static UINT32 bmp_mask_shift(UINT32 m) {
  UINT32 s = 0u;
  while (m != 0u && (m & 1u) == 0u) {
    m >>= 1;
    s++;
  }
  return s;
}

static UINT32 bmp_mask_max(UINT32 m) {
  UINT32 s = bmp_mask_shift(m);
  UINT32 v = (s < 32u) ? (m >> s) : 0u;
  if (v == 0u) return 1u;
  if (v > 0xFFFFFFu) v = 0xFFFFFFu;
  return v;
}

static UINT32 bmp_chan(UINT32 px, UINT32 mask) {
  UINT32 s, v, max;

  if (mask == 0u) return 0u;
  s = bmp_mask_shift(mask);
  v = (px & mask) >> s;
  max = bmp_mask_max(mask);
  return (v * 255u + max / 2u) / max;
}

int imgview_bmp_decode(const UINT8 *file, UINT32 len, UINT32 *pixels,
                       UINT32 pixel_cap, UINT32 dims[2]) {
  UINT32 off, dib, w, h, bpp, comp, clrused = 0u, stride, row_off;
  UINT32 cw, ch, dy, dx;
  int topdown = 0;
  const UINT8 *pal = NULL;
  UINT32 pal_n = 0u;
  UINT32 rm = 0u, gm = 0u, bm = 0u;

  if (!imgview_is_bmp(file, len) || len < 54u) return -1;
  off = bmp_le32(file + 10u);
  dib = bmp_le32(file + 14u);
  if (dib < 40u || dib > len - 14u) return -1;
  w = bmp_le32(file + 18u);
  h = bmp_le32(file + 22u);
  if ((INT32)h < 0) {
    topdown = 1;
    h = (UINT32)(-(INT32)h);
  }
  bpp = bmp_le16(file + 28u);
  comp = bmp_le32(file + 30u);
  if (bmp_le16(file + 26u) != 1u) return -1;
  if (w == 0u || h == 0u || w > 4096u || h > 4096u) return -1;
  if (dib >= 44u) clrused = bmp_le32(file + 46u);
  if (comp == 0u && bpp == 16u) {
    rm = 0x7C00u;
    gm = 0x03E0u;
    bm = 0x001Fu;
  } else if (comp == 0u) {
    rm = gm = bm = 0u;
  } else if (comp == 3u) {
    if (dib >= 52u) {
      rm = bmp_le32(file + 54u);
      gm = bmp_le32(file + 58u);
      bm = bmp_le32(file + 62u);
    } else if (len >= 14u + dib + 12u) {
      rm = bmp_le32(file + 14u + dib);
      gm = bmp_le32(file + 14u + dib + 4u);
      bm = bmp_le32(file + 14u + dib + 8u);
    } else {
      return -1;
    }
  } else {
    return -1;
  }
  if (!(bpp == 1u || bpp == 4u || bpp == 8u || bpp == 16u ||
        bpp == 24u || bpp == 32u)) return -1;
  if (bpp <= 8u) {
    UINT32 avail;
    if (off < 14u + dib || off > len) return -1;
    avail = (off - (14u + dib)) / 4u;
    pal = file + 14u + dib;
    if (clrused == 0u) clrused = 1u << bpp;
    if (clrused > 256u || clrused > avail) clrused = avail;
    if (clrused == 0u) return -1;
    pal_n = clrused;
  }
  stride = ((w * bpp + 31u) / 32u) * 4u;
  if (h > (len - off) / stride || off > len) return -1;
  if (imgview_fit_dims((int)w, (int)h, &cw, &ch) != 0) return -1;
  if (cw == 0u || ch == 0u || (UINT64)cw * (UINT64)ch > (UINT64)pixel_cap)
    return -1;

  for (dy = 0; dy < ch; dy++) {
    UINT32 sy = (UINT32)((UINT64)dy * h / ch);
    if (!topdown) sy = h - 1u - sy;
    row_off = off + sy * stride;
    for (dx = 0; dx < cw; dx++) {
      UINT32 sx = (UINT32)((UINT64)dx * w / cw);
      UINT32 r = 0u, g = 0u, b = 0u;

      if (bpp == 1u) {
        UINT32 idx = (file[row_off + (sx >> 3)] >> (7u - (sx & 7u))) & 1u;
        if (idx >= pal_n) return -1;
        b = pal[idx * 4u];
        g = pal[idx * 4u + 1u];
        r = pal[idx * 4u + 2u];
      } else if (bpp == 4u) {
        UINT8 v = file[row_off + (sx >> 1)];
        UINT32 idx = (sx & 1u) ? (v & 15u) : (v >> 4);
        if (idx >= pal_n) return -1;
        b = pal[idx * 4u];
        g = pal[idx * 4u + 1u];
        r = pal[idx * 4u + 2u];
      } else if (bpp == 8u) {
        UINT32 idx = file[row_off + sx];
        if (idx >= pal_n) return -1;
        b = pal[idx * 4u];
        g = pal[idx * 4u + 1u];
        r = pal[idx * 4u + 2u];
      } else if (bpp == 16u) {
        UINT32 px = bmp_le16(file + row_off + sx * 2u);
        r = bmp_chan(px, rm);
        g = bmp_chan(px, gm);
        b = bmp_chan(px, bm);
      } else if (bpp == 24u) {
        const UINT8 *q = file + row_off + sx * 3u;
        b = q[0];
        g = q[1];
        r = q[2];
      } else {
        const UINT8 *q = file + row_off + sx * 4u;
        if (comp == 3u && rm != 0u) {
          UINT32 px = bmp_le32(q);
          r = bmp_chan(px, rm);
          g = bmp_chan(px, gm);
          b = bmp_chan(px, bm);
        } else {
          b = q[0];
          g = q[1];
          r = q[2];
        }
      }
      pixels[(UINT64)dy * cw + dx] =
          0xFF000000u | (r << 16) | (g << 8) | b;
    }
  }
  dims[0] = cw;
  dims[1] = ch;
  return 0;
}
