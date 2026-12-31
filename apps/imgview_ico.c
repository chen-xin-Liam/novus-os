/* Windows ICO decoder: picks the largest directory entry and decodes either
 * the embedded PNG (Vista+ icons) or the classic DIB image with its palette
 * and 32-bit alpha / 24-bit BGR / 16-bit 555 / 1-4-8-bit palette formats.
 * The 1-bit AND mask is not needed to show the colour image; 32-bit icons
 * carry real alpha and are flattened over white like PNG. */

static UINT32 ico_le16(const UINT8 *p) {
  return (UINT32)p[0] | ((UINT32)p[1] << 8);
}

static UINT32 ico_le32(const UINT8 *p) {
  return (UINT32)p[0] | ((UINT32)p[1] << 8) | ((UINT32)p[2] << 16) |
         ((UINT32)p[3] << 24);
}

static int imgview_is_ico(const UINT8 *file, UINT32 len) {
  if (file == NULL || len < 22u) return 0;
  if (file[0] != 0 || file[1] != 0 || file[2] != 1 || file[3] != 0) return 0;
  {
    UINT32 n = ico_le16(file + 4u);
    if (n == 0u || n > 64u || 6u + n * 16u > len) return 0;
  }
  return 1;
}

static int imgview_ico_pick(const UINT8 *file, UINT32 len, UINT32 *off,
                            UINT32 *bytes) {
  UINT32 n, i, best = 0u, best_area = 0u, best_bpp = 0u;
  int found = 0;

  if (!imgview_is_ico(file, len)) return -1;
  n = ico_le16(file + 4u);
  for (i = 0; i < n; i++) {
    const UINT8 *e = file + 6u + i * 16u;
    UINT32 w = e[0] ? e[0] : 256u;
    UINT32 h = e[1] ? e[1] : 256u;
    UINT32 bpp = ico_le16(e + 6u);
    UINT32 sz = ico_le32(e + 8u);
    UINT32 at = ico_le32(e + 12u);
    UINT32 area = w * h;
    if (w == 0u || h == 0u || w > 4096u || h > 4096u || sz == 0u ||
        at > len || sz > len - at) continue;
    if (!found || area > best_area || (area == best_area && bpp > best_bpp)) {
      found = 1;
      best = i;
      best_area = area;
      best_bpp = bpp;
    }
  }
  if (!found) return -1;
  {
    const UINT8 *e = file + 6u + best * 16u;
    *bytes = ico_le32(e + 8u);
    *off = ico_le32(e + 12u);
  }
  return 0;
}

static int ico_dib_decode(const UINT8 *dib, UINT32 len, UINT32 *pixels,
                          UINT32 pixel_cap, UINT32 dims[2]) {
  UINT32 hs, w, hraw, bpp, comp, clrused = 0u, palette_n = 0u;
  UINT32 pdata, stride, cw, ch, dy, dx;
  int topdown = 0;
  const UINT8 *pal;
  UINT32 rm = 0x7C00u, gm = 0x03E0u, bm = 0x001Fu;

  if (len < 40u) return -1;
  hs = ico_le32(dib);
  if (hs < 40u || hs > len) return -1;
  w = ico_le32(dib + 4u);
  hraw = ico_le32(dib + 8u);
  if ((INT32)hraw < 0) { topdown = 1; hraw = (UINT32)(-(INT32)hraw); }
  if (hraw < 2u) return -1;
  hraw /= 2u; /* DIB height includes the 1-bit AND mask below the XOR data */
  bpp = ico_le16(dib + 14u);
  comp = ico_le32(dib + 16u);
  if (hs >= 36u) clrused = ico_le32(dib + 32u);
  if (w == 0u || hraw == 0u || w > 4096u || hraw > 4096u) return -1;
  if (!(bpp == 1u || bpp == 4u || bpp == 8u || bpp == 16u ||
        bpp == 24u || bpp == 32u)) return -1;
  if (comp != 0u && comp != 3u) return -1;
  if (bpp <= 8u) {
    if (clrused == 0u) clrused = 1u << bpp;
    if (clrused > 256u) clrused = 256u;
    palette_n = clrused;
    if (palette_n * 4u > len - hs) return -1;
    pal = dib + hs;
  } else {
    pal = NULL;
  }
  pdata = hs + palette_n * 4u;
  if (comp == 3u && bpp == 16u && pdata + 12u <= len) {
    rm = ico_le32(dib + pdata);
    gm = ico_le32(dib + pdata + 4u);
    bm = ico_le32(dib + pdata + 8u);
    pdata += 12u;
  }
  stride = ((w * bpp + 31u) / 32u) * 4u;
  if (pdata > len || hraw > (len - pdata) / stride) return -1;
  if (imgview_fit_dims((int)w, (int)hraw, &cw, &ch) != 0) return -1;
  if (cw == 0u || ch == 0u || (UINT64)cw * (UINT64)ch > (UINT64)pixel_cap)
    return -1;

  for (dy = 0; dy < ch; dy++) {
    UINT32 sy = (UINT32)((UINT64)dy * hraw / ch);
    if (!topdown) sy = hraw - 1u - sy;
    for (dx = 0; dx < cw; dx++) {
      UINT32 sx = (UINT32)((UINT64)dx * w / cw);
      const UINT8 *row = dib + pdata + sy * stride;
      UINT32 r = 0u, g = 0u, b = 0u, a = 255u;

      if (bpp == 1u) {
        UINT32 idx = (row[sx >> 3] >> (7u - (sx & 7u))) & 1u;
        if (idx >= palette_n) return -1;
        b = pal[idx * 4u]; g = pal[idx * 4u + 1u]; r = pal[idx * 4u + 2u];
      } else if (bpp == 4u) {
        UINT8 v = row[sx >> 1];
        UINT32 idx = (sx & 1u) ? (v & 15u) : (v >> 4);
        if (idx >= palette_n) return -1;
        b = pal[idx * 4u]; g = pal[idx * 4u + 1u]; r = pal[idx * 4u + 2u];
      } else if (bpp == 8u) {
        UINT32 idx = row[sx];
        if (idx >= palette_n) return -1;
        b = pal[idx * 4u]; g = pal[idx * 4u + 1u]; r = pal[idx * 4u + 2u];
      } else if (bpp == 16u) {
        UINT32 px = ico_le16(row + sx * 2u);
        r = bmp_chan(px, rm);
        g = bmp_chan(px, gm);
        b = bmp_chan(px, bm);
      } else if (bpp == 24u) {
        b = row[sx * 3u]; g = row[sx * 3u + 1u]; r = row[sx * 3u + 2u];
      } else {
        b = row[sx * 4u]; g = row[sx * 4u + 1u]; r = row[sx * 4u + 2u];
        a = row[sx * 4u + 3u];
      }
      if (a != 255u) {
        r = (r * a + 255u * (255u - a) + 127u) / 255u;
        g = (g * a + 255u * (255u - a) + 127u) / 255u;
        b = (b * a + 255u * (255u - a) + 127u) / 255u;
      }
      pixels[(UINT64)dy * cw + dx] = 0xFF000000u | (r << 16) | (g << 8) | b;
    }
  }
  dims[0] = cw;
  dims[1] = ch;
  return 0;
}

int imgview_ico_decode(const UINT8 *file, UINT32 len, UINT32 *pixels,
                       UINT32 pixel_cap, UINT32 dims[2]) {
  UINT32 off = 0u, bytes = 0u;

  if (imgview_ico_pick(file, len, &off, &bytes) != 0) return -1;
  if (bytes >= 8u && imgview_is_png(file + off, bytes)) {
    return imgview_png_decode(file + off, bytes, pixels, pixel_cap, dims);
  }
  return ico_dib_decode(file + off, bytes, pixels, pixel_cap, dims);
}
