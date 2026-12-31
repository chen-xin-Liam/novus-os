/* ---- GIF ---------------------------------------------------------------
 * The file manager hands the viewer GIF as well as JPEG, so the window has
 * to decode it. A GIF is one logical screen plus a chain of blocks: an
 * optional global colour table, per-frame graphic-control blocks
 * (transparent index, disposal method, delay) and image blocks carrying
 * LZW-compressed palette indices. An animated file stacks partial frames,
 * and what the user should see is the composite after the last frame - not
 * the first one, and not a single frame drawn over whatever the window
 * happened to hold.
 *
 * Everything is composited straight into a canvas the size of the window
 * (512x320 at most): each frame pixel goes through the same fit factor the
 * JPEG path uses, so a 4096-pixel-wide GIF never needs a 16 MiB canvas and
 * anything that fits the window stays pixel-exact. Disposal 2 ("restore to
 * background") refills the frame rectangle with the background colour;
 * disposal 3 ("restore to previous") keeps one canvas copy from before that
 * frame, allocated only when a file actually asks for it. The LZW tables are
 * 4096 entries each, the size the format's 12-bit codes allow.
 *
 * The parser is total in the same sense as the EXIF reader: any malformed
 * block, an out-of-range dimension, a code that runs past the dictionary or
 * a frame that stops mid-stream fails the decode with -1 instead of walking
 * off the buffer or drawing half a picture. */

#define GIF_MAX_SIDE 4096u

/* Sub-block chain: length byte, that many bytes, repeated, ended by 0. */
typedef struct {
  const UINT8 *file;
  UINT32 len;
  UINT32 pos;
  UINT32 left;
  int ended;
} gif_blocks;

static int gif_blocks_open(gif_blocks *b, const UINT8 *file, UINT32 len,
                           UINT32 pos) {
  b->file = file;
  b->len = len;
  b->pos = pos;
  b->left = 0u;
  b->ended = 0;
  return (pos < len) ? 0 : -1;
}

static int gif_blocks_byte(gif_blocks *b) {
  while (b->left == 0u) {
    UINT32 n;

    if (b->ended || b->pos >= b->len) return -1;
    n = b->file[b->pos++];
    if (n == 0u) {
      b->ended = 1;
      return -1;
    }
    b->left = n;
  }
  b->left--;
  return (int)b->file[b->pos++];
}

/* Position just past the chain that starts at `pos` (the first length byte).
 * A truncated chain reports len, so the caller's loop ends instead of
 * reading stale bytes. */
static UINT32 gif_skip_blocks(const UINT8 *file, UINT32 len, UINT32 pos) {
  while (pos < len) {
    UINT32 n = file[pos++];

    if (n == 0u) return pos;
    if (n > len - pos) return len;
    pos += n;
  }
  return len;
}

typedef struct {
  gif_blocks *b;
  UINT32 buf;
  int bits;
} gif_bits;

/* Codes are packed least-significant-bit first and never straddle a
 * sub-block boundary in a way the format cares about, so the reader just
 * refills from the byte stream. `size` is at most 12, so 32 bits hold it. */
static int gif_code(gif_bits *r, int size) {
  int value;

  while (r->bits < size) {
    int c = gif_blocks_byte(r->b);

    if (c < 0) return -1;
    r->buf |= (UINT32)c << r->bits;
    r->bits += 8;
  }
  value = (int)(r->buf & ((1u << size) - 1u));
  r->buf >>= size;
  r->bits -= size;
  return value;
}

/* One frame's destination: palette, rectangle on the logical screen and the
 * next slot in storage order. */
typedef struct {
  const UINT8 *pal;
  UINT32 pal_n;
  int transparent;  /* index left untouched, -1 when the frame has none */
  UINT32 left, top;
  UINT32 fw, fh;    /* frame size, in storage (interlaced) order */
  UINT32 sw, sh;    /* logical screen */
  UINT32 *px;
  UINT32 cw, ch;    /* canvas = what the window shows */
  int interlace;
  int pass;
  UINT32 row;   /* next storage row the decoder will hand out */
  UINT32 cur;   /* storage row of the pixel being written */
  UINT32 col;
  UINT32 done;
} gif_frame;

/* Next storage row of an interlaced frame: rows 0,8,16..., then 4,12,...,
 * then 2,6,..., then 1,3,5... - the format's four passes. A plain frame is
 * just 0,1,2...; -1 means every row has been handed out. */
static int gif_row_next(gif_frame *f) {
  static const UINT8 start[4] = {0u, 4u, 2u, 1u};
  static const UINT8 step[4] = {8u, 8u, 4u, 2u};

  if (!f->interlace) {
    if (f->row >= f->fh) return -1;
    return (int)f->row++;
  }
  while (f->pass < 4) {
    UINT32 row = f->row;

    if (row >= f->fh) {
      f->pass++;
      if (f->pass >= 4) return -1;
      f->row = start[f->pass];
      continue;
    }
    f->row = row + step[f->pass];
    return (int)row;
  }
  return -1;
}

static void gif_put_one(gif_frame *f, int index) {
  UINT32 sx, sy, dx, dy;



  f->done++;
  if (f->cur < f->fh && f->col < f->fw) {
    sx = f->left + f->col;
    sy = f->top + f->cur;
    if (sx < f->sw && sy < f->sh) {
      dx = (UINT32)((UINT64)sx * (UINT64)f->cw / f->sw);
      dy = (UINT32)((UINT64)sy * (UINT64)f->ch / f->sh);
      if (dx >= f->cw) dx = f->cw - 1u;
      if (dy >= f->ch) dy = f->ch - 1u;
      if (index != f->transparent && index >= 0 &&
          (UINT32)index < f->pal_n && f->pal != NULL) {
        const UINT8 *c = f->pal + (UINT32)index * 3u;

        f->px[(UINT64)dy * f->cw + dx] =
            0xFF000000u | ((UINT32)c[0] << 16) | ((UINT32)c[1] << 8) | c[2];
      }
    }
  }
  f->col++;
  if (f->col >= f->fw) {
    int row;

    f->col = 0u;
    row = gif_row_next(f);
    f->cur = (row < 0) ? f->fh : (UINT32)row;
  }
}

static UINT16 gif_prefix[4096];
static UINT8 gif_suffix[4096];
static UINT8 gif_stack[4096];

/* Write the string that ends at `code` (a literal or a dictionary entry) in
 * display order and report its first byte, which is what a following
 * dictionary entry needs. */
static int gif_expand(int code, int clear, gif_frame *f, UINT32 *first) {
  int sp = 0;
  UINT32 guard = 0;

  while (code >= clear) {
    if (code >= 4096 || sp >= 4096 || ++guard > 4096u) return -1;
    gif_stack[sp++] = gif_suffix[code];
    code = gif_prefix[code];
  }
  if (code < 0) return -1;
  gif_stack[sp++] = (UINT8)code;
  *first = (UINT32)gif_stack[sp - 1];
  while (sp > 0) gif_put_one(f, gif_stack[--sp]);
  return 0;
}

/* Decode one image block's LZW stream at `pos` (the byte after the minimum
 * code size) into `f`. Returns 0 and sets `out_pos` past the sub-block chain,
 * or -1 on a stream that cannot be decoded. */
static int gif_lzw(const UINT8 *file, UINT32 len, UINT32 pos, int min_size,
                   gif_frame *f, UINT32 *out_pos) {
  gif_blocks b;
  gif_bits bits;
  int clear, end, next, size, prev = -1;
  UINT32 limit;

  if (min_size < 2 || min_size > 8) return -1;
  if (gif_blocks_open(&b, file, len, pos) != 0) return -1;
  bits.b = &b;
  bits.buf = 0u;
  bits.bits = 0;
  clear = 1 << min_size;
  end = clear + 1;
  next = end + 1;
  size = min_size + 1;
  limit = f->fw * f->fh;
  if (limit == 0u) return -1;
  for (;;) {
    int code = gif_code(&bits, size);
    UINT32 first = 0u;

    if (code < 0) return -1;
    if (code == clear) {
      size = min_size + 1;
      next = end + 1;
      prev = -1;
      continue;
    }
    if (code == end) break;
    if (prev < 0) {
      /* First code after a clear is always a literal. */
      if (code >= clear) return -1;
      gif_put_one(f, code);
      prev = code;
      if (f->done > limit) return -1;
      continue;
    }
    if (code < next) {
      if (gif_expand(code, clear, f, &first) != 0) return -1;
    } else if (code == next && next < 4096) {
      /* KwKwK: the code being defined is used before it exists. */
      if (gif_expand(prev, clear, f, &first) != 0) return -1;
      gif_put_one(f, (int)first);
    } else {
      return -1;
    }
    if (next < 4096) {
      gif_prefix[next] = (UINT16)prev;
      gif_suffix[next] = (UINT8)first;
      next++;
      /* Codes up to 2^size-1 fit in the current width; the first code
       * that no longer does is the one after the table reaches 2^size. */
      if (next == (1 << size) && size < 12) size++;
    }
    prev = code;
    if (f->done > limit) return -1;
  }
  /* Whatever the encoder left after the end code is not ours to interpret,
   * but the next block starts after the chain's terminator. If the end code
   * arrived before the last data byte of a sub-block, skip the rest of that
   * sub-block before walking to its terminator. */
  if (b.ended) {
    *out_pos = b.pos;
  } else {
    UINT32 p = b.pos + b.left;

    if (p > len) p = len;
    *out_pos = gif_skip_blocks(file, len, p);
  }
  return 0;
}

static UINT32 gif_color(const UINT8 *pal, UINT32 n, UINT32 index,
                        UINT32 fallback) {
  if (pal == NULL || index >= n) return fallback;
  return 0xFF000000u | ((UINT32)pal[index * 3u] << 16) |
         ((UINT32)pal[index * 3u + 1u] << 8) | pal[index * 3u + 2u];
}

static void gif_fill_rect(UINT32 *px, UINT32 cw, UINT32 ch, const UINT32 *r,
                          UINT32 color) {
  UINT32 x, y;

  for (y = r[1]; y < r[3] && y < ch; y++) {
    for (x = r[0]; x < r[2] && x < cw; x++) px[(UINT64)y * cw + x] = color;
  }
}

static void gif_copy_rect(UINT32 *dst, const UINT32 *src, UINT32 cw, UINT32 ch,
                          const UINT32 *r) {
  UINT32 x, y;

  for (y = r[1]; y < r[3] && y < ch; y++) {
    for (x = r[0]; x < r[2] && x < cw; x++)
      dst[(UINT64)y * cw + x] = src[(UINT64)y * cw + x];
  }
}

static int imgview_is_gif(const UINT8 *file, UINT32 len) {
  if (file == NULL || len < 6u) return 0;
  if (file[0] != 'G' || file[1] != 'I' || file[2] != 'F' || file[3] != '8') {
    return 0;
  }
  return (file[4] == '7' || file[4] == '9') && file[5] == 'a';
}

static int gif_decode_core(const UINT8 *file, UINT32 len, UINT32 want_frame,
                           UINT32 *pixels, UINT32 pixel_cap, UINT32 dims[2],
                           UINT32 *out_frames, UINT32 *out_delay) {
  UINT32 sw, sh, packed, pos, gct_n = 0u;
  const UINT8 *gct = NULL;
  UINT32 cw, ch, canvas_px, bg = 0xFFFFFFFFu;
  UINT32 *canvas;
  UINT32 *saved = NULL;
  UINT32 prev_rect[4] = {0u, 0u, 0u, 0u};
  int prev_disposal = 1;
  int disposal = 0, transparent = -1;
  int have_frame = 0;
  UINT32 frames = 0u;
  UINT32 frame_delay = 100u;
  UINT32 last_delay = 100u;

  if (file == NULL || pixels == NULL || dims == NULL || len < 13u) return -1;
  sw = (UINT32)file[6] | ((UINT32)file[7] << 8);
  sh = (UINT32)file[8] | ((UINT32)file[9] << 8);
  packed = file[10];
  if (sw == 0u || sh == 0u || sw > GIF_MAX_SIDE || sh > GIF_MAX_SIDE) return -1;
  pos = 13u;
  if (packed & 0x80u) {
    gct_n = 1u << ((packed & 7u) + 1u);
    if (gct_n * 3u > len - pos) return -1;
    gct = file + pos;
    pos += gct_n * 3u;
  }
  if (gct != NULL && (UINT32)file[11] < gct_n) {
    bg = gif_color(gct, gct_n, file[11], 0xFFFFFFFFu);
  }
  if (imgview_fit_dims((int)sw, (int)sh, &cw, &ch) != 0) return -1;
  if (cw == 0u || ch == 0u) return -1;
  if ((UINT64)cw * (UINT64)ch > (UINT64)pixel_cap) return -1;
  canvas_px = cw * ch;
  canvas = jpeg_scratch_alloc((UINT64)canvas_px * sizeof(UINT32));
  if (canvas == NULL) return -1;
  {
    UINT32 i;

    for (i = 0; i < canvas_px; i++) canvas[i] = bg;
  }

  while (pos < len) {
    UINT8 tag = file[pos++];

    if (tag == 0x3Bu) break; /* trailer */
    if (tag == 0x00u) continue; /* padding some writers emit */
    if (tag == 0x21u) {
      UINT8 label;

      if (pos >= len) return -1;
      label = file[pos++];
      if (label == 0xF9u) {
        UINT32 n;

        if (pos >= len) return -1;
        n = file[pos++];
        if (n > len - pos) return -1;
        if (n == 4u) {
          UINT32 p = file[pos];
          UINT32 d = (UINT32)file[pos + 1u] |
                     ((UINT32)file[pos + 2u] << 8);

          disposal = (int)((p >> 2) & 7u);
          transparent = (p & 1u) ? (int)file[pos + 3u] : -1;
          frame_delay = d * 10u;
          if (frame_delay == 0u) frame_delay = 100u;
        }
        pos += n;
        pos = gif_skip_blocks(file, len, pos);
      } else {
        /* Comment, application and plain-text extensions carry nothing the
         * picture needs. */
        pos = gif_skip_blocks(file, len, pos);
      }
      if (pos >= len) return -1;
      continue;
    }
    if (tag != 0x2Cu) return -1; /* not a block a GIF may carry here */
    {
      UINT32 left, top, fw, fh, ipacked;
      const UINT8 *pal = gct;
      UINT32 pal_n = gct_n;
      int frame_disposal = disposal;
      int frame_transparent = transparent;
      gif_frame fr;
      UINT32 rect[4];
      int min_size;

      if (len - pos < 9u) return -1;
      left = (UINT32)file[pos] | ((UINT32)file[pos + 1u] << 8);
      top = (UINT32)file[pos + 2u] | ((UINT32)file[pos + 3u] << 8);
      fw = (UINT32)file[pos + 4u] | ((UINT32)file[pos + 5u] << 8);
      fh = (UINT32)file[pos + 6u] | ((UINT32)file[pos + 7u] << 8);
      ipacked = file[pos + 8u];
      pos += 9u;
      if (ipacked & 0x80u) {
        UINT32 n = 1u << ((ipacked & 7u) + 1u);

        if (n * 3u > len - pos) return -1;
        pal = file + pos;
        pal_n = n;
        pos += n * 3u;
      }
      if (pos >= len) return -1;
      min_size = file[pos++];
      rect[0] = (UINT32)((UINT64)left * (UINT64)cw / sw);
      rect[1] = (UINT32)((UINT64)top * (UINT64)ch / sh);
      rect[2] = (UINT32)((UINT64)(left + fw) * (UINT64)cw / sw);
      rect[3] = (UINT32)((UINT64)(top + fh) * (UINT64)ch / sh);
      if (rect[0] >= cw) rect[0] = cw - 1u;
      if (rect[1] >= ch) rect[1] = ch - 1u;
      if (rect[2] > cw) rect[2] = cw;
      if (rect[3] > ch) rect[3] = ch;
      if (rect[2] < rect[0]) rect[2] = rect[0];
      if (rect[3] < rect[1]) rect[3] = rect[1];

      /* Previous frame's disposal decides what survives under this one. */
      if (have_frame) {
        if (prev_disposal == 2) {
          gif_fill_rect(canvas, cw, ch, prev_rect, bg);
        } else if (prev_disposal == 3 && saved != NULL) {
          gif_copy_rect(canvas, saved, cw, ch, prev_rect);
        }
      }
      if (frame_disposal == 3 && saved == NULL) {
        /* Only files that ask for "restore to previous" pay for the copy. */
        saved = jpeg_scratch_alloc((UINT64)canvas_px * sizeof(UINT32));
        if (saved == NULL) return -1;
      }
      if (frame_disposal == 3) {
        memcpy(saved, canvas, (UINTN)canvas_px * sizeof(UINT32));
      }

      if (fw == 0u || fh == 0u) {
        pos = gif_skip_blocks(file, len, pos);
      } else {
        int first_row;

        fr.pal = pal;
        fr.pal_n = pal_n;
        fr.transparent = frame_transparent;
        fr.left = left;
        fr.top = top;
        fr.fw = fw;
        fr.fh = fh;
        fr.sw = sw;
        fr.sh = sh;
        fr.px = canvas;
        fr.cw = cw;
        fr.ch = ch;
        fr.interlace = (ipacked & 0x40u) ? 1 : 0;
        fr.pass = 0;
        fr.row = 0u;
        fr.cur = 0u;
        fr.col = 0u;
        fr.done = 0u;
        first_row = gif_row_next(&fr);
        fr.cur = (first_row < 0) ? fh : (UINT32)first_row;
        if (gif_lzw(file, len, pos, min_size, &fr, &pos) != 0) return -1;
      }
      prev_disposal = frame_disposal;
      prev_rect[0] = rect[0];
      prev_rect[1] = rect[1];
      prev_rect[2] = rect[2];
      prev_rect[3] = rect[3];
      have_frame = 1;
      frames++;
      last_delay = frame_delay;
      frame_delay = 100u;
      disposal = 0; /* a control block applies to one image only */
      transparent = -1;
      if (want_frame != 0xFFFFFFFFu && frames - 1u == want_frame) {
        memcpy(pixels, canvas, (UINTN)canvas_px * sizeof(UINT32));
        dims[0] = cw;
        dims[1] = ch;
        if (out_frames != NULL) *out_frames = 0u;
        if (out_delay != NULL) *out_delay = last_delay;
        return 0;
      }
    }
  }
  if (frames == 0u) return -1;
  memcpy(pixels, canvas, (UINTN)canvas_px * sizeof(UINT32));
  dims[0] = cw;
  dims[1] = ch;
  if (out_frames != NULL) *out_frames = frames;
  if (out_delay != NULL) *out_delay = last_delay;
  return 0;
}

int imgview_gif_decode(const UINT8 *file, UINT32 len, UINT32 *pixels,
                       UINT32 pixel_cap, UINT32 dims[2]) {
  return gif_decode_core(file, len, 0xFFFFFFFFu, pixels, pixel_cap, dims,
                         NULL, NULL);
}

int imgview_gif_decode_at(const UINT8 *file, UINT32 len, UINT32 frame,
                          UINT32 *pixels, UINT32 pixel_cap, UINT32 dims[2],
                          UINT32 *delay_ms) {
  return gif_decode_core(file, len, frame, pixels, pixel_cap, dims, NULL,
                         delay_ms);
}

/* Structure-only pass: count frames and read the first frame's delay without
 * running LZW, so the playback UI can set up transport controls cheaply. */
static int imgview_gif_info(const UINT8 *file, UINT32 len, UINT32 *frames,
                            UINT32 *delay_ms, UINT32 *width, UINT32 *height) {
  UINT32 sw, sh, packed, pos, gct_n = 0u, n = 0u;
  UINT32 first_delay = 100u;
  int pending_delay = 0;

  if (file == NULL || len < 13u) return -1;
  sw = (UINT32)file[6] | ((UINT32)file[7] << 8);
  sh = (UINT32)file[8] | ((UINT32)file[9] << 8);
  packed = file[10];
  if (sw == 0u || sh == 0u || sw > GIF_MAX_SIDE || sh > GIF_MAX_SIDE) return -1;
  pos = 13u;
  if (packed & 0x80u) {
    gct_n = 1u << ((packed & 7u) + 1u);
    if (gct_n * 3u > len - pos) return -1;
    pos += gct_n * 3u;
  }
  while (pos < len) {
    UINT8 tag = file[pos++];
    if (tag == 0x3Bu) break;
    if (tag == 0x00u) continue;
    if (tag == 0x21u) {
      UINT8 label;
      if (pos >= len) return -1;
      label = file[pos++];
      if (label == 0xF9u) {
        UINT32 b;
        if (pos >= len) return -1;
        b = file[pos++];
        if (b > len - pos) return -1;
        if (b == 4u) {
          UINT32 d = (UINT32)file[pos + 1u] |
                     ((UINT32)file[pos + 2u] << 8);
          pending_delay = (int)d;
        }
        pos += b;
        pos = gif_skip_blocks(file, len, pos);
      } else {
        pos = gif_skip_blocks(file, len, pos);
      }
      if (pos >= len) return -1;
      continue;
    }
    if (tag != 0x2Cu) return -1;
    if (len - pos < 10u) return -1;
    {
      UINT32 ipacked = file[pos + 8u];
      pos += 9u;
      if (ipacked & 0x80u) {
        UINT32 cn = 1u << ((ipacked & 7u) + 1u);
        if (cn * 3u > len - pos) return -1;
        pos += cn * 3u;
      }
      pos++;
      pos = gif_skip_blocks(file, len, pos);
    }
    if (n == 0u) {
      first_delay = (UINT32)pending_delay * 10u;
      if (first_delay == 0u) first_delay = 100u;
    }
    pending_delay = 0;
    n++;
    if (pos > len) return -1;
  }
  if (n == 0u) return -1;
  if (frames != NULL) *frames = n;
  if (delay_ms != NULL) *delay_ms = first_delay;
  if (width != NULL) *width = sw;
  if (height != NULL) *height = sh;
  return 0;
}
