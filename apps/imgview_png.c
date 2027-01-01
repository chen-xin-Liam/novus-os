/* PNG decoder for the built-in image/video player.
 *
 * PNG is the most common lossless web/screenshot format; the viewer used to
 * answer every .png with "cannot decode". This decoder keeps the same budget
 * as the JPEG/GIF paths: only the fitted 512x320 output surface is held in
 * the pixel buffer, while the zlib stream is inflated directly into one
 * filtered scanline at a time (plus the 32 KiB LZ77 history), so a 4096x4096
 * PNG never needs a 64 MiB canvas. Supported: colour types 0/2/3/4/6, bit
 * depths 1/2/4/8/16, tRNS transparency, all five PNG filters, stored/fixed/
 * dynamic deflate blocks. Interlaced (Adam7) files are rejected rather than
 * drawn with wrong row spacing. */

#define PNG_MAX_IDAT 512
static UINT32 png_seg_off[PNG_MAX_IDAT];
static UINT32 png_seg_len[PNG_MAX_IDAT];

typedef struct {
  int nseg;
  int seg;
  UINT32 pos;
  UINT32 bitbuf;
  int bitcnt;
} png_in;

static UINT32 png_be32(const UINT8 *p) {
  return ((UINT32)p[0] << 24) | ((UINT32)p[1] << 16) |
         ((UINT32)p[2] << 8) | (UINT32)p[3];
}

static int png_read_byte(png_in *s, const UINT8 *file) {
  while (s->seg < s->nseg) {
    if (s->pos < png_seg_len[s->seg]) {
      return (int)file[png_seg_off[s->seg] + s->pos++];
    }
    s->seg++;
    s->pos = 0u;
  }
  return -1;
}

static int png_bits(png_in *s, const UINT8 *file, int n, UINT32 *out) {
  UINT32 v = 0u;
  int i;

  for (i = 0; i < n; i++) {
    if (s->bitcnt == 0) {
      int b = png_read_byte(s, file);
      if (b < 0) return -1;
      s->bitbuf = (UINT32)b;
      s->bitcnt = 8;
    }
    v |= (s->bitbuf & 1u) << i;
    s->bitbuf >>= 1;
    s->bitcnt--;
  }
  if (out != NULL) *out = v;
  return 0;
}

typedef struct {
  UINT16 count[16];
  UINT16 sym[320];
} png_huff;

static void png_huff_build(png_huff *h, const UINT8 *lens, int n) {
  UINT16 offs[16];
  int i;
  UINT32 sum = 0u;

  memset(h->count, 0, sizeof(h->count));
  for (i = 0; i < n; i++) h->count[lens[i]]++;
  h->count[0] = 0;
  for (i = 1; i <= 15; i++) {
    offs[i] = (UINT16)sum;
    sum += h->count[i];
  }
  for (i = 0; i < n; i++) {
    if (lens[i] != 0u) h->sym[offs[lens[i]]++] = (UINT16)i;
  }
}

static int png_huff_decode(png_in *s, const UINT8 *file, const png_huff *h) {
  UINT32 code = 0u, first = 0u, index = 0u, bit;
  int len;

  for (len = 1; len <= 15; len++) {
    if (png_bits(s, file, 1, &bit) != 0) return -1;
    code |= bit;
    if (code >= first && code - first < h->count[len]) {
      return (int)h->sym[index + (code - first)];
    }
    index += h->count[len];
    first += h->count[len];
    first <<= 1;
    code <<= 1;
  }
  return -1;
}

typedef struct {
  UINT32 width, height;
  UINT32 cw, ch;
  int color_type;
  int bit_depth;
  int channels;
  UINT32 row_bytes;
  UINT32 bpp;
  UINT8 *prev;
  UINT8 *cur;
  UINT8 *hist;
  UINT32 hist_pos;
  UINT32 total_out;
  UINT32 rowfill;
  UINT32 y;
  UINT32 next_dy;
  UINT32 *out;
  const UINT8 *pal;
  int pal_n;
  int have_trns;
  UINT32 trns0, trns1, trns2;
  const UINT8 *trns_pal;
  UINT32 trns_pal_n;
} png_ctx;

static UINT32 png_scale(UINT32 v, UINT32 max) {
  if (max == 255u) return v;
  if (max == 65535u) return (v * 255u + 32767u) / 65535u;
  return (v * 255u + max / 2u) / max;
}

static UINT32 png_sample_u32(const UINT8 *p, int bd) {
  if (bd == 16) return ((UINT32)p[0] << 8) | p[1];
  return p[0];
}

static int png_row_done(png_ctx *c, UINT32 y) {
  UINT8 *row = c->cur + 1u;
  UINT8 *prev = c->prev;
  UINT32 i;
  UINT32 bpp = c->bpp;
  UINT32 rb = c->row_bytes;
  UINT8 ft = c->cur[0];

  if (ft > 4u) return -1;
  for (i = 0; i < rb; i++) {
    UINT32 a = (i >= bpp) ? row[i - bpp] : 0u;
    UINT32 b = (prev != NULL) ? prev[i + 1u] : 0u;
    UINT32 cc = (prev != NULL && i >= bpp) ? prev[i + 1u - bpp] : 0u;
    UINT32 x = row[i];
    UINT32 v;

    if (ft == 0u) {
      v = x;
    } else if (ft == 1u) {
      v = x + a;
    } else if (ft == 2u) {
      v = x + b;
    } else if (ft == 3u) {
      v = x + ((a + b) >> 1);
    } else {
      int p = (int)a + (int)b - (int)cc;
      int pa = p > (int)a ? p - (int)a : (int)a - p;
      int pb = p > (int)b ? p - (int)b : (int)b - p;
      int pc = p > (int)cc ? p - (int)cc : (int)cc - p;
      UINT32 pr = (pa <= pb && pa <= pc) ? a : (pb <= pc ? b : cc);
      v = x + pr;
    }
    row[i] = (UINT8)(v & 0xFFu);
  }

  while (c->next_dy < c->ch &&
         (UINT64)c->next_dy * c->height / c->ch == y) {
    UINT32 dy = c->next_dy;
    UINT32 dx;

    for (dx = 0; dx < c->cw; dx++) {
      UINT32 sx = (UINT32)((UINT64)dx * c->width / c->cw);
      UINT32 r = 0u, g = 0u, b = 0u, a = 255u;
      int bd = c->bit_depth;
      const UINT8 *rp = row;

      if (c->color_type == 3) {
        UINT32 bitoff = sx * (UINT32)bd;
        UINT32 idx = (rp[bitoff >> 3] >> (8 - bd - (int)(bitoff & 7u))) &
                     ((1u << bd) - 1u);
        if ((int)idx < c->pal_n && c->pal != NULL) {
          r = c->pal[idx * 3u];
          g = c->pal[idx * 3u + 1u];
          b = c->pal[idx * 3u + 2u];
        }
        if (c->trns_pal != NULL && idx < c->trns_pal_n) a = c->trns_pal[idx];
      } else if (bd < 8) {
        UINT32 bitoff = sx * (UINT32)bd;
        UINT32 raw = (rp[bitoff >> 3] >> (8 - bd - (int)(bitoff & 7u))) &
                     ((1u << bd) - 1u);
        UINT32 max = (1u << bd) - 1u;
        UINT32 v = png_scale(raw, max);
        r = g = b = v;
        if (c->have_trns && raw == c->trns0) a = 0u;
      } else if (c->color_type == 0) {
        UINT32 raw = png_sample_u32(rp + sx * (UINT32)(bd / 8), bd);
        r = g = b = png_scale(raw, bd == 16 ? 65535u : 255u);
        if (c->have_trns && raw == c->trns0) a = 0u;
      } else if (c->color_type == 2) {
        UINT32 step = (UINT32)(bd / 8);
        const UINT8 *q = rp + sx * 3u * step;
        UINT32 rr = png_sample_u32(q, bd);
        UINT32 gg = png_sample_u32(q + step, bd);
        UINT32 bb = png_sample_u32(q + 2u * step, bd);
        UINT32 max = bd == 16 ? 65535u : 255u;
        r = png_scale(rr, max);
        g = png_scale(gg, max);
        b = png_scale(bb, max);
        if (c->have_trns && rr == c->trns0 && gg == c->trns1 &&
            bb == c->trns2) a = 0u;
      } else if (c->color_type == 4) {
        UINT32 step = (UINT32)(bd / 8);
        const UINT8 *q = rp + sx * 2u * step;
        UINT32 raw = png_sample_u32(q, bd);
        UINT32 av = png_sample_u32(q + step, bd);
        UINT32 max = bd == 16 ? 65535u : 255u;
        r = g = b = png_scale(raw, max);
        a = png_scale(av, max);
      } else {
        UINT32 step = (UINT32)(bd / 8);
        const UINT8 *q = rp + sx * 4u * step;
        UINT32 rr = png_sample_u32(q, bd);
        UINT32 gg = png_sample_u32(q + step, bd);
        UINT32 bb = png_sample_u32(q + 2u * step, bd);
        UINT32 av = png_sample_u32(q + 3u * step, bd);
        UINT32 max = bd == 16 ? 65535u : 255u;
        r = png_scale(rr, max);
        g = png_scale(gg, max);
        b = png_scale(bb, max);
        a = png_scale(av, max);
      }
      if (a != 255u) {
        r = (r * a + 255u * (255u - a) + 127u) / 255u;
        g = (g * a + 255u * (255u - a) + 127u) / 255u;
        b = (b * a + 255u * (255u - a) + 127u) / 255u;
      }
      c->out[(UINT64)dy * c->cw + dx] =
          0xFF000000u | (r << 16) | (g << 8) | b;
    }
    c->next_dy++;
  }

  {
    UINT8 *t = c->prev;
    c->prev = c->cur;
    c->cur = t;
  }
  return 0;
}

static int png_emit(png_ctx *c, UINT8 b) {
  if (c->y >= c->height) return -1;
  c->hist[c->hist_pos & 32767u] = b;
  c->hist_pos++;
  c->total_out++;
  c->cur[c->rowfill++] = b;
  if (c->rowfill == c->row_bytes + 1u) {
    if (png_row_done(c, c->y) != 0) return -1;
    c->y++;
    c->rowfill = 0u;
  }
  return 0;
}

static int png_copy_match(png_ctx *c, UINT32 dist, UINT32 len) {
  UINT32 i;

  if (dist == 0u || dist > 32768u || dist > c->total_out) return -1;
  for (i = 0; i < len; i++) {
    UINT8 b = c->hist[(c->hist_pos - dist) & 32767u];
    if (png_emit(c, b) != 0) return -1;
  }
  return 0;
}

static int png_inflate_rows(const UINT8 *file, png_in *in, png_ctx *ctx,
                            png_huff *lit, png_huff *dist) {
  static const UINT16 len_base[29] = {
      3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
      35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
  static const UINT8 len_extra[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1,
                                      1, 1, 2, 2, 2, 2, 3, 3, 3, 3,
                                      4, 4, 4, 4, 5, 5, 5, 5, 0};
  static const UINT16 dist_base[30] = {
      1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
      257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193,
      12289, 16385, 24577};
  static const UINT8 dist_extra[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3,
                                       4, 4, 5, 5, 6, 6, 7, 7, 8, 8,
                                       9, 9, 10, 10, 11, 11, 12, 12,
                                       13, 13};
  static const UINT8 clen_order[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5,
                                       11, 4, 12, 3, 13, 2, 14, 1, 15};
  UINT8 lens[320];
  int final = 0;

  {
    int cmf = png_read_byte(in, file);
    int flg = png_read_byte(in, file);

    if (cmf < 0 || flg < 0) return -1;
    if ((cmf & 15) != 8 || (cmf >> 4) > 7) return -1;
    if (((cmf * 256 + flg) % 31) != 0 || (flg & 0x20) != 0) return -1;
    in->bitbuf = 0u;
    in->bitcnt = 0;
  }

  do {
    UINT32 v;
    int btype;

    if (png_bits(in, file, 1, &v) != 0) return -1;
    final = (int)v;
    if (png_bits(in, file, 2, &v) != 0) return -1;
    btype = (int)v;
    if (btype == 0) {
      int b0, b1, b2, b3;
      UINT32 n, nn, i;

      in->bitbuf = 0u;
      in->bitcnt = 0;
      b0 = png_read_byte(in, file);
      b1 = png_read_byte(in, file);
      b2 = png_read_byte(in, file);
      b3 = png_read_byte(in, file);
      if (b0 < 0 || b1 < 0 || b2 < 0 || b3 < 0) return -1;
      n = (UINT32)b0 | ((UINT32)b1 << 8);
      nn = (UINT32)b2 | ((UINT32)b3 << 8);
      if ((n ^ 0xFFFFu) != nn) return -1;
      for (i = 0; i < n; i++) {
        int b = png_read_byte(in, file);
        if (b < 0) return -1;
        if (png_emit(ctx, (UINT8)b) != 0) return -1;
      }
    } else if (btype == 1 || btype == 2) {
      if (btype == 1) {
        UINT8 ll[288], dl[32];
        int i;
        for (i = 0; i < 144; i++) ll[i] = 8;
        for (; i < 256; i++) ll[i] = 9;
        for (; i < 280; i++) ll[i] = 7;
        for (; i < 288; i++) ll[i] = 8;
        for (i = 0; i < 32; i++) dl[i] = 5;
        png_huff_build(lit, ll, 288);
        png_huff_build(dist, dl, 32);
      } else {
        UINT32 hlit, hdist, hclen, i;
        UINT8 clen[19];
        png_huff ch;

        if (png_bits(in, file, 5, &hlit) != 0) return -1;
        hlit += 257u;
        if (png_bits(in, file, 5, &hdist) != 0) return -1;
        hdist += 1u;
        if (png_bits(in, file, 4, &hclen) != 0) return -1;
        hclen += 4u;
        if (hlit > 286u || hdist > 30u) return -1;
        memset(clen, 0, sizeof(clen));
        for (i = 0; i < hclen; i++) {
          if (png_bits(in, file, 3, &v) != 0) return -1;
          clen[clen_order[i]] = (UINT8)v;
        }
        png_huff_build(&ch, clen, 19);
        memset(lens, 0, sizeof(lens));
        i = 0u;
        while (i < hlit + hdist) {
          int sym = png_huff_decode(in, file, &ch);
          if (sym < 0) return -1;
          if (sym < 16) {
            lens[i++] = (UINT8)sym;
          } else {
            UINT32 rep, val = 0u;
            if (sym == 16) {
              if (i == 0u) return -1;
              if (png_bits(in, file, 2, &v) != 0) return -1;
              rep = v + 3u;
              val = lens[i - 1u];
            } else if (sym == 17) {
              if (png_bits(in, file, 3, &v) != 0) return -1;
              rep = v + 3u;
            } else if (sym == 18) {
              if (png_bits(in, file, 7, &v) != 0) return -1;
              rep = v + 11u;
            } else {
              return -1;
            }
            if (rep > hlit + hdist - i) return -1;
            while (rep-- > 0u) lens[i++] = (UINT8)val;
          }
        }
        png_huff_build(lit, lens, (int)hlit);
        png_huff_build(dist, lens + hlit, (int)hdist);
      }
      for (;;) {
        int sym = png_huff_decode(in, file, lit);
        if (sym < 0) return -1;
        if (sym < 256) {
          if (png_emit(ctx, (UINT8)sym) != 0) return -1;
        } else if (sym == 256) {
          break;
        } else if (sym <= 285) {
          UINT32 extra, len, dsym, d, dbits;
          if (png_bits(in, file, len_extra[sym - 257], &extra) != 0)
            return -1;
          len = (UINT32)len_base[sym - 257] + extra;
          dsym = 0u;
          {
            int ds = png_huff_decode(in, file, dist);
            if (ds < 0 || ds > 29) return -1;
            dsym = (UINT32)ds;
          }
          dbits = dist_extra[dsym];
          if (png_bits(in, file, (int)dbits, &extra) != 0) return -1;
          d = (UINT32)dist_base[dsym] + extra;
          if (png_copy_match(ctx, d, len) != 0) return -1;
        } else {
          return -1;
        }
      }
    } else {
      return -1;
    }
  } while (!final);
  return 0;
}

static int imgview_is_png(const UINT8 *file, UINT32 len) {
  static const UINT8 sig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
  return file != NULL && len >= 8u && memcmp(file, sig, 8) == 0;
}

int imgview_png_decode(const UINT8 *file, UINT32 len, UINT32 *pixels,
                       UINT32 pixel_cap, UINT32 dims[2]) {
  UINT32 pos, width = 0u, height = 0u, cw, ch;
  int bit_depth = 0, color_type = -1, interlace = 0;
  const UINT8 *pal = NULL, *trns = NULL;
  UINT32 pal_n = 0u, trns_len = 0u;
  int nseg = 0, got_ihdr = 0;
  png_ctx ctx;
  png_huff *lit;
  png_huff *dist;
  png_in in;

  if (!imgview_is_png(file, len)) return -1;
  pos = 8u;
  while (pos + 12u <= len) {
    UINT32 clen = png_be32(file + pos);
    const UINT8 *type = file + pos + 4u;
    const UINT8 *data = file + pos + 8u;

    if (clen > len - pos - 12u) return -1;
    if (type[0] == 'I' && type[1] == 'H' && type[2] == 'D' && type[3] == 'R') {
      if (clen != 13u || got_ihdr) return -1;
      width = png_be32(data);
      height = png_be32(data + 4u);
      bit_depth = data[8];
      color_type = data[9];
      if (data[10] != 0u || data[11] != 0u) return -1;
      interlace = data[12];
      got_ihdr = 1;
    } else if (type[0] == 'P' && type[1] == 'L' && type[2] == 'T' &&
               type[3] == 'E') {
      pal = data;
      pal_n = clen / 3u;
      if (clen % 3u != 0u || pal_n == 0u || pal_n > 256u) return -1;
    } else if (type[0] == 't' && type[1] == 'R' && type[2] == 'N' &&
               type[3] == 'S') {
      trns = data;
      trns_len = clen;
    } else if (type[0] == 'I' && type[1] == 'D' && type[2] == 'A' &&
               type[3] == 'T') {
      if (!got_ihdr) return -1;
      if (clen == 0u) continue;
      if (nseg >= PNG_MAX_IDAT) return -1;
      png_seg_off[nseg] = pos + 8u;
      png_seg_len[nseg] = clen;
      nseg++;
    } else if (type[0] == 'I' && type[1] == 'E' && type[2] == 'N' &&
               type[3] == 'D') {
      break;
    }
    pos += 12u + clen;
  }
  if (!got_ihdr || nseg == 0 || width == 0u || height == 0u ||
      width > 4096u || height > 4096u || interlace != 0) {
    return -1;
  }
  if (bit_depth != 1 && bit_depth != 2 && bit_depth != 4 &&
      bit_depth != 8 && bit_depth != 16) {
    return -1;
  }
  if (color_type == 0) {
    if (!(bit_depth == 1 || bit_depth == 2 || bit_depth == 4 ||
          bit_depth == 8 || bit_depth == 16)) return -1;
  } else if (color_type == 2) {
    if (!(bit_depth == 8 || bit_depth == 16)) return -1;
  } else if (color_type == 3) {
    if (!(bit_depth == 1 || bit_depth == 2 || bit_depth == 4 ||
          bit_depth == 8) || pal == NULL) return -1;
  } else if (color_type == 4) {
    if (!(bit_depth == 8 || bit_depth == 16)) return -1;
  } else if (color_type == 6) {
    if (!(bit_depth == 8 || bit_depth == 16)) return -1;
  } else {
    return -1;
  }
  if (imgview_fit_dims((int)width, (int)height, &cw, &ch) != 0) return -1;
  if (cw == 0u || ch == 0u || (UINT64)cw * (UINT64)ch > (UINT64)pixel_cap)
    return -1;

  memset(&ctx, 0, sizeof(ctx));
  ctx.width = width;
  ctx.height = height;
  ctx.cw = cw;
  ctx.ch = ch;
  ctx.color_type = color_type;
  ctx.bit_depth = bit_depth;
  ctx.channels = color_type == 0 ? 1 : color_type == 2 ? 3 :
                 color_type == 3 ? 1 : color_type == 4 ? 2 : 4;
  ctx.row_bytes = (width * (UINT32)ctx.channels * (UINT32)bit_depth + 7u) / 8u;
  ctx.bpp = ((UINT32)ctx.channels * (UINT32)bit_depth + 7u) / 8u;
  if (ctx.bpp == 0u) ctx.bpp = 1u;
  if (ctx.row_bytes == 0u || ctx.row_bytes > (1u << 20)) return -1;
  ctx.out = pixels;
  ctx.pal = pal;
  ctx.pal_n = (int)pal_n;
  if (trns != NULL) {
    if (color_type == 0 && trns_len >= 2u) {
      ctx.have_trns = 1;
      ctx.trns0 = ((UINT32)trns[0] << 8) | trns[1];
      if (bit_depth < 16) ctx.trns0 &= (1u << bit_depth) - 1u;
    } else if (color_type == 2 && trns_len >= 6u) {
      ctx.have_trns = 1;
      ctx.trns0 = ((UINT32)trns[0] << 8) | trns[1];
      ctx.trns1 = ((UINT32)trns[2] << 8) | trns[3];
      ctx.trns2 = ((UINT32)trns[4] << 8) | trns[5];
      if (bit_depth < 16) {
        UINT32 m = (1u << bit_depth) - 1u;
        ctx.trns0 &= m;
        ctx.trns1 &= m;
        ctx.trns2 &= m;
      }
    } else if (color_type == 3) {
      ctx.trns_pal = trns;
      ctx.trns_pal_n = trns_len;
    }
  }
  ctx.prev = jpeg_scratch_alloc((UINT64)ctx.row_bytes + 1u);
  ctx.cur = jpeg_scratch_alloc((UINT64)ctx.row_bytes + 1u);
  ctx.hist = jpeg_scratch_alloc(32768u);
  lit = jpeg_scratch_alloc(sizeof(png_huff));
  dist = jpeg_scratch_alloc(sizeof(png_huff));
  if (ctx.prev == NULL || ctx.cur == NULL || ctx.hist == NULL ||
      lit == NULL || dist == NULL) return -1;

  memset(&in, 0, sizeof(in));
  in.nseg = nseg;
  if (png_inflate_rows(file, &in, &ctx, lit, dist) != 0) return -1;
  if (ctx.y != height || ctx.rowfill != 0u || ctx.next_dy != ch) return -1;
  dims[0] = cw;
  dims[1] = ch;
  return 0;
}
