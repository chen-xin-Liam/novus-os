/* Netpbm (PPM/PGM/PBM) decoder: the simplest portable image family and a
 * frequent output of command-line tools. Supports binary P4/P5/P6 and ASCII
 * P1/P2/P3 with the same fitted nearest-neighbour output as the other codecs. */

static int pnm_ws(UINT8 c) {
  return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' ||
         c == '\f';
}

static int pnm_token(const UINT8 *file, UINT32 len, UINT32 *pos, UINT32 *out) {
  UINT32 p = *pos;

  for (;;) {
    while (p < len && pnm_ws(file[p])) p++;
    if (p < len && file[p] == '#') {
      while (p < len && file[p] != '\n') p++;
      continue;
    }
    break;
  }
  if (p >= len || file[p] < '0' || file[p] > '9') return -1;
  {
    UINT32 v = 0u;
    while (p < len && file[p] >= '0' && file[p] <= '9') {
      if (v > 100000u) return -1;
      v = v * 10u + (UINT32)(file[p] - '0');
      p++;
    }
    *pos = p;
    *out = v;
  }
  return 0;
}

static int imgview_is_pnm(const UINT8 *file, UINT32 len) {
  if (file == NULL || len < 3u || file[0] != 'P') return 0;
  if (file[1] < '1' || file[1] > '6') return 0;
  return pnm_ws(file[2]) || file[2] == '#';
}

static int imgview_pnm_info(const UINT8 *file, UINT32 len, UINT32 *w,
                            UINT32 *h) {
  int kind;
  UINT32 pos = 2u, vw, vh;

  if (!imgview_is_pnm(file, len)) return -1;
  kind = file[1] - '0';
  if (pnm_token(file, len, &pos, &vw) != 0 ||
      pnm_token(file, len, &pos, &vh) != 0) return -1;
  if (vw == 0u || vh == 0u || vw > 4096u || vh > 4096u) return -1;
  if (kind != 1 && kind != 4) {
    UINT32 mv;
    if (pnm_token(file, len, &pos, &mv) != 0 || mv == 0u || mv > 65535u)
      return -1;
  }
  if (w != NULL) *w = vw;
  if (h != NULL) *h = vh;
  return 0;
}

int imgview_pnm_decode(const UINT8 *file, UINT32 len, UINT32 *pixels,
                       UINT32 pixel_cap, UINT32 dims[2]) {
  int kind;
  UINT32 pos = 2u, w, h, maxv = 1u, cw, ch, dy, dx;
  UINT32 bytes_per_sample;

  if (!imgview_is_pnm(file, len)) return -1;
  kind = file[1] - '0';
  if (pnm_token(file, len, &pos, &w) != 0 || pnm_token(file, len, &pos, &h) != 0)
    return -1;
  if (kind != 1 && kind != 4) {
    if (pnm_token(file, len, &pos, &maxv) != 0) return -1;
  }
  if (w == 0u || h == 0u || w > 4096u || h > 4096u || maxv == 0u ||
      maxv > 65535u) return -1;
  if (imgview_fit_dims((int)w, (int)h, &cw, &ch) != 0) return -1;
  if (cw == 0u || ch == 0u || (UINT64)cw * (UINT64)ch > (UINT64)pixel_cap)
    return -1;
  if (kind >= 4) {
    if (pos >= len) return -1;
    pos++; /* single whitespace after the last header token */
    bytes_per_sample = (maxv > 255u) ? 2u : 1u;
    if (kind == 4) {
      UINT32 stride = (w + 7u) / 8u;
      if (h > (len - pos) / stride) return -1;
    } else if (kind == 5) {
      if (h > (len - pos) / (w * bytes_per_sample)) return -1;
    } else {
      if (h > (len - pos) / (w * 3u * bytes_per_sample)) return -1;
    }
  } else {
    bytes_per_sample = 1u;
  }

  for (dy = 0; dy < ch; dy++) {
    UINT32 sy = (UINT32)((UINT64)dy * h / ch);
    for (dx = 0; dx < cw; dx++) {
      UINT32 sx = (UINT32)((UINT64)dx * w / cw);
      UINT32 r = 0u, g = 0u, b = 0u;

      if (kind == 4) {
        UINT32 stride = (w + 7u) / 8u;
        UINT32 bit = (file[pos + sy * stride + (sx >> 3)] >> (7u - (sx & 7u))) & 1u;
        r = g = b = bit ? 0u : 255u;
      } else if (kind == 5) {
        UINT32 i = sy * w + sx;
        UINT32 v;
        if (bytes_per_sample == 2u) {
          const UINT8 *q = file + pos + i * 2u;
          if ((UINT32)(q - file) + 1u >= len) return -1;
          v = ((UINT32)q[0] << 8) | q[1];
        } else {
          if (pos + i >= len) return -1;
          v = file[pos + i];
        }
        r = g = b = (v * 255u + maxv / 2u) / maxv;
      } else if (kind == 6) {
        UINT32 i = (sy * w + sx) * 3u;
        UINT32 rr, gg, bb;
        if (bytes_per_sample == 2u) {
          const UINT8 *q = file + pos + i * 2u;
          if ((UINT32)(q - file) + 5u >= len) return -1;
          rr = ((UINT32)q[0] << 8) | q[1];
          gg = ((UINT32)q[2] << 8) | q[3];
          bb = ((UINT32)q[4] << 8) | q[5];
        } else {
          if (pos + i + 2u >= len) return -1;
          rr = file[pos + i];
          gg = file[pos + i + 1u];
          bb = file[pos + i + 2u];
        }
        r = (rr * 255u + maxv / 2u) / maxv;
        g = (gg * 255u + maxv / 2u) / maxv;
        b = (bb * 255u + maxv / 2u) / maxv;
      } else {
        UINT32 n = (kind == 3) ? 3u : 1u;
        UINT32 vals[3] = {0u, 0u, 0u};
        UINT32 k;
        /* ASCII formats are small; walk from the start each pixel so the
         * parser stays stateless and total. */
        UINT32 p = pos;
        UINT32 idx = ((sy * w + sx) * n);
        UINT32 at = 0u;
        for (k = 0; k < idx + n; k++) {
          UINT32 v;
          if (pnm_token(file, len, &p, &v) != 0) return -1;
          if (k >= idx) vals[at++] = v;
        }
        if (kind == 1) {
          r = g = b = vals[0] ? 0u : 255u;
        } else if (kind == 2) {
          r = g = b = (vals[0] * 255u + maxv / 2u) / maxv;
        } else {
          r = (vals[0] * 255u + maxv / 2u) / maxv;
          g = (vals[1] * 255u + maxv / 2u) / maxv;
          b = (vals[2] * 255u + maxv / 2u) / maxv;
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
