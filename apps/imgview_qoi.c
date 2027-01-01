/* QOI ("Quite OK Image") decoder: a compact lossless format used by many
 * small tools and game engines. Streams source rows; supports RGB/RGBA and
 * all six chunk forms, flattening alpha over white like PNG. */

static int imgview_is_qoi(const UINT8 *file, UINT32 len) {
  return file != NULL && len >= 22u && file[0] == 'q' && file[1] == 'o' &&
         file[2] == 'i' && file[3] == 'f';
}

static UINT32 qoi_pack(UINT32 r, UINT32 g, UINT32 b, UINT32 a) {
  if (a != 255u) {
    r = (r * a + 255u * (255u - a) + 127u) / 255u;
    g = (g * a + 255u * (255u - a) + 127u) / 255u;
    b = (b * a + 255u * (255u - a) + 127u) / 255u;
  }
  return 0xFF000000u | (r << 16) | (g << 8) | b;
}

int imgview_qoi_decode(const UINT8 *file, UINT32 len, UINT32 *pixels,
                       UINT32 pixel_cap, UINT32 dims[2]) {
  UINT32 w, h, cw, ch, pos = 14u, i, total;
  UINT32 idx[64];
  UINT32 px = 0xFF000000u; /* r,g,b,a packed as AARRGGBB */
  UINT32 run = 0u;
  UINT32 *row;
  UINT32 fy, dy, dx;

  if (!imgview_is_qoi(file, len)) return -1;
  w = ((UINT32)file[4] << 24) | ((UINT32)file[5] << 16) |
      ((UINT32)file[6] << 8) | file[7];
  h = ((UINT32)file[8] << 24) | ((UINT32)file[9] << 16) |
      ((UINT32)file[10] << 8) | file[11];
  if (w == 0u || h == 0u || w > 4096u || h > 4096u) return -1;
  if (file[12] != 3u && file[12] != 4u) return -1;
  if (file[13] > 1u) return -1;
  if (imgview_fit_dims((int)w, (int)h, &cw, &ch) != 0) return -1;
  if (cw == 0u || ch == 0u || (UINT64)cw * (UINT64)ch > (UINT64)pixel_cap)
    return -1;
  row = jpeg_scratch_alloc((UINT64)w * sizeof(UINT32));
  if (row == NULL) return -1;
  for (i = 0; i < 64u; i++) idx[i] = 0u;

  total = w * h;
  for (fy = 0; fy < h; fy++) {
    UINT32 x;
    for (x = 0; x < w; x++) {
      UINT32 r, g, b, a;
      if (run > 0u) {
        run--;
      } else {
        UINT8 op;
        if (pos >= len) return -1;
        op = file[pos++];
        if (op == 0xFEu) {
          if (pos + 3u > len) return -1;
          px = 0xFF000000u | ((UINT32)file[pos] << 16) |
               ((UINT32)file[pos + 1u] << 8) | file[pos + 2u];
          pos += 3u;
        } else if (op == 0xFFu) {
          if (pos + 4u > len) return -1;
          px = ((UINT32)file[pos] << 24) | ((UINT32)file[pos + 1u] << 16) |
               ((UINT32)file[pos + 2u] << 8) | file[pos + 3u];
          pos += 4u;
        } else if (op < 0x40u) {
          px = idx[op & 63u];
        } else if (op < 0x80u) {
          r = ((px >> 16) & 0xFFu) + ((op >> 4) & 3u) - 2u;
          g = ((px >> 8) & 0xFFu) + ((op >> 2) & 3u) - 2u;
          b = (px & 0xFFu) + (op & 3u) - 2u;
          a = (px >> 24) & 0xFFu;
          r &= 0xFFu; g &= 0xFFu; b &= 0xFFu;
          px = (a << 24) | (r << 16) | (g << 8) | b;
        } else if (op < 0xC0u) {
          UINT32 b2;
          int vg;
          if (pos >= len) return -1;
          b2 = file[pos++];
          r = (px >> 16) & 0xFFu;
          g = (px >> 8) & 0xFFu;
          b = px & 0xFFu;
          a = (px >> 24) & 0xFFu;
          vg = (int)(op & 0x3Fu) - 32;
          r = (r + (UINT32)vg + (((b2 >> 4) & 15u)) - 8u) & 0xFFu;
          g = (g + (UINT32)vg) & 0xFFu;
          b = (b + (UINT32)vg + (b2 & 15u) - 8u) & 0xFFu;
          px = (a << 24) | (r << 16) | (g << 8) | b;
        } else {
          run = op & 0x3Fu; /* repeat the current pixel run more times */
        }
        {
          UINT32 hash = (((px >> 16) & 255u) * 3u + ((px >> 8) & 255u) * 5u +
                         (px & 255u) * 7u + ((px >> 24) & 255u) * 11u) & 63u;
          idx[hash] = px;
        }
      }
      r = (px >> 16) & 0xFFu;
      g = (px >> 8) & 0xFFu;
      b = px & 0xFFu;
      a = (px >> 24) & 0xFFu;
      row[x] = qoi_pack(r, g, b, a);
    }
    for (dy = (fy * ch) / h; dy < ch && (UINT64)dy * h / ch == fy; dy++) {
      for (dx = 0; dx < cw; dx++) {
        UINT32 sx = (UINT32)((UINT64)dx * w / cw);
        pixels[(UINT64)dy * cw + dx] = row[sx];
      }
    }
  }
  if (total == 0u) return -1;
  dims[0] = cw;
  dims[1] = ch;
  return 0;
}
