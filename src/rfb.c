/*
 * XNETFTP - VNC server (RFB 3.3 / 3.7 / 3.8, RFC 6143).
 *
 * Copyright (c) 2026 Haltero / Abstract.  MIT licence, see LICENSE.
 *
 * One viewer at a time, port 5900, no password: a new viewer replaces the
 * old one (a viewer that died keeps nothing locked).  The screen is
 * compared with a copy of what was last sent, a few lines at a time, and
 * only the 16 x 16 tiles that changed are sent, with the Hextile encoding
 * when the viewer has it, Raw otherwise.  The Atari mouse pointer is drawn
 * in screen memory, so it is sent like the rest of the picture.
 *
 * The screen is read as it is in memory (see struct rfb_fb in rfb.h): with
 * bit planes, the server's own pixel format is 8 bits with a colour map,
 * so a tile costs few bytes; a viewer may ask for any true colour format.
 */
#include <string.h>
#include "rfb.h"
#include "tcp.h"

#define TILE       16
#define MAX_TX     80                     /* 1280 pixels wide at most    */
#define MAX_TY     64                     /* 1024 lines at most          */
#define BAND       2                      /* tile rows compared per step */
#define STRIDE     8                      /* lines looked at per pass: 1 in 8 */
#define STEP_MS    10                     /* between two steps of a pass */
#define IDLE_MS    500                    /* between passes, at least... */
#define IDLE_X     8                      /* ...and 8 times the pass cost */
#define ACTIVE_MS  40                     /* the same while the viewer   */
#define ACTIVE_X   2                      /* moves or types              */
#define ACTIVE_FOR 2000                   /* busy after input            */
#define HINT_MS    40                     /* the pointer is drawn at the next VBL */
#define TILE_MAX   1100                   /* one encoded tile + header   */
#define OUT_MAX    (3 * TCP_MSS)          /* tiles gathered into full segments */
#define CLIP_MAX   4096                   /* text copied on the PC, kept */
#define KEY_MS     20                     /* between two pasted keys     */
#define LINE_MS    200                    /* after a pasted line         */
#define HELD_MS    1000                   /* shortcut release never seen */
#define MOD_MS     100                    /* modifier kept after its key is read */
#define PQ         16                     /* pointer events waiting      */
#define BTN_GAP    45                     /* between two button changes  */
#define DCLICK_ATARI 220                  /* slower: the Atari sees two clicks */
#define DCLICK_PC  500                    /* ... but the PC meant a double click */
#define DCLICK_NEAR 4

enum { R_NONE, R_VERSION, R_SECURITY, R_INIT, R_NORMAL };

static struct tcp_listener *listener;
static struct {
  tcp_conn *c;
  int      state, minor;
  ip4_t    ip;
  /* input */
  uint8_t  in[64];
  unsigned inlen;
  uint32_t skip;                          /* cut text still to ignore    */
  uint32_t cut;                           /* cut text still to keep      */
  int      mods;                          /* viewer's Shift 1, Control 2, Alt 4 */
  /* paste: text copied on the PC, typed on Shift+Insert or Ctrl+Alt+V */
  uint8_t  clip[CLIP_MAX];
  unsigned clip_n, clip_i;
  int      clip_on;
  uint32_t clip_held;                     /* shortcut key still down     */
  uint32_t clip_next, held_until;
  uint32_t reboot_at;                     /* Ctrl+Alt+Del from the viewer */
  uint32_t mod_up[4], key_at;             /* modifier releases kept back */
  unsigned mod_up_n;
  /* pointer: button changes spaced so that the AES sees each one */
  struct { int16_t x, y; uint8_t m; } pq[PQ];
  unsigned pq_n;
  int      p_applied, p_last, p_changed, p_twice;
  uint32_t p_change_at, p_press_at;
  int      p_press_x, p_press_y;
  unsigned encs;                          /* SetEncodings entries to come */
  /* the screen and the copy of what was sent */
  struct rfb_fb fb;
  uint8_t *shadow;
  uint32_t shadow_size;
  int      tx, ty;                        /* tiles across, down          */
  int      tbytes;                        /* bytes of one tile row       */
  uint8_t  dirty[MAX_TY][MAX_TX];
  int      any_dirty;                     /* a tile was marked since the last count */
  int      scan_ty, phase;
  uint32_t next_step, active_until;
  int      pass_changed;
  uint32_t pass_cost;                     /* ms spent comparing, this pass */
  int      px0, py0, px1, py1;            /* pointer: before, after      */
  uint32_t hint_at;                       /* when to resend around it    */
  uint32_t rgb[256];
  int      ncolors, map_sent;
  /* the viewer */
  int      want, full;                    /* a request is waiting        */
  int      hextile, desksize, resized;
  int      bpp, bigend, truecol, rmax, gmax, bmax, rsh, gsh, bsh;
  uint32_t xlat[256];
  uint8_t  xlat8[256];                    /* the same, for 8-bit viewers */
  /* the update being sent */
  uint8_t  pf_new[16];                    /* SetPixelFormat, applied     */
  int      pf_pending;                    /* between two updates         */
  int      sending, in_rect, all_coded, ready;
  uint16_t nrect, rect_i;
  int      fx, fy;                        /* where to look for the next  */
  int      rx, ry, rw;                    /* current rectangle, in tiles */
  int      tile_i;                        /* next tile in it             */
  uint8_t  out[OUT_MAX];
  unsigned outlen, outpos;
  uint32_t updates, bytes;
} R;

static void reset(void);
#ifdef __MINT__
void p2c_tile(const uint8_t *src, long bpl, long planes, long h, uint8_t *dst);
#endif

/* ------------------------------------------------------------ helpers */
/* The screen memory is slow (on a Falcon in 256 colours, the video takes
 * most of it) and the C library compares byte by byte: these work on
 * 32-bit words.  Lines and shadow are 4-byte aligned on the Atari. */
static int same_words(const uint8_t *a, const uint8_t *b, unsigned n)
{
  const uint32_t *x = (const uint32_t *)a, *y = (const uint32_t *)b;
  for (n >>= 2; n; n--) if (*x++ != *y++) return 0;
  return 1;
}

static void *mem_set(void *d, int v, uint32_t n) { return memset(d, v, n); }

static void mark_all(void) { mem_set(R.dirty, 1, sizeof(R.dirty)); R.any_dirty = 1; }

static unsigned put_pixel(uint8_t *o, uint32_t v)
{
  switch (R.bpp) {
  case 8:  o[0] = (uint8_t)v; return 1;
  case 16:
    if (R.bigend) { o[0] = (uint8_t)(v >> 8); o[1] = (uint8_t)v; }
    else          { o[0] = (uint8_t)v; o[1] = (uint8_t)(v >> 8); }
    return 2;
  default:
    if (R.bigend) put32(o, v);
    else { o[0] = (uint8_t)v; o[1] = (uint8_t)(v >> 8); o[2] = (uint8_t)(v >> 16); o[3] = (uint8_t)(v >> 24); }
    return 4;
  }
}

/* a colour 0xRRGGBB in the viewer's true colour format */
static uint32_t true_colour(uint32_t rgb)
{
  uint32_t r = (rgb >> 16) & 255, g = (rgb >> 8) & 255, b = rgb & 255;
  return ((r * R.rmax + 127) / 255) << R.rsh | ((g * R.gmax + 127) / 255) << R.gsh |
         ((b * R.bmax + 127) / 255) << R.bsh;
}

static void build_xlat(void)
{
  int i;
  for (i = 0; i < 256; i++) {
    R.xlat[i] = R.truecol ? true_colour(i < R.ncolors ? R.rgb[i] : 0) : (uint32_t)i;
    R.xlat8[i] = (uint8_t)R.xlat[i];
  }
}

/* the pixel the viewer gets for a screen value (index, or RGB565) */
static uint32_t client_pixel(unsigned v)
{
  uint32_t r, g, b;
  if (R.fb.planes <= 8) return R.xlat[v & 255];
  r = (v >> 11) & 31; g = (v >> 5) & 63; b = v & 31;
  if (!R.truecol) return ((r >> 2) << 0) | ((g >> 3) << 3) | ((b >> 3) << 6);   /* BGR233 */
  return true_colour((r * 255 / 31) << 16 | (g * 255 / 63) << 8 | (b * 255 / 31));
}

/* spread[b]: the 8 bits of b as 8 bytes holding 0 or 1, first pixel in
 * the top byte of .hi.  Bit planes become pixels with 2 OR per byte. */
static struct { uint32_t hi, lo; } spread[256];

static void spread_init(void)
{
  int b, k;
  for (b = 0; b < 256; b++) {
    uint32_t hi = 0, lo = 0;
    for (k = 0; k < 4; k++) {
      hi |= (uint32_t)((b >> (7 - k)) & 1) << (24 - 8 * k);
      lo |= (uint32_t)((b >> (3 - k)) & 1) << (24 - 8 * k);
    }
    spread[b].hi = hi; spread[b].lo = lo;
  }
}

/* RGB565 screen: one tile as viewer pixels */
static void read_tile(int tx, int ty, uint32_t *val, int *pw, int *ph)
{
  int w = R.fb.w - tx * TILE, h = R.fb.h - ty * TILE, x, y;
  const uint8_t *r = R.fb.base + (uint32_t)ty * TILE * R.fb.bpl + (uint32_t)tx * R.tbytes;
  if (w > TILE) w = TILE;
  if (h > TILE) h = TILE;
  *pw = w; *ph = h;
  for (y = 0; y < h; y++, r += R.fb.bpl)
    for (x = 0; x < w; x++) val[y * w + x] = client_pixel(get16(r + 2 * x));
}

/* Bit planes: copy one full tile to the shadow (it is sent as it is now)
 * and, if it is not all one colour, convert it to colour indexes, 16 per
 * line.  Returns 1 if it is all one colour (then only px[0] is set).  The
 * screen is read once, by 32-bit words; the conversion reads the copy. */
static int tile8(uint32_t off, uint8_t *px, int h)
{
  const uint8_t *row = R.fb.base + off;
  uint8_t *sh = R.shadow + off;
  int y, p, planes = R.fb.planes, tb = R.tbytes, solid = 1;
  unsigned bpl = R.fb.bpl;
  if (tb >= 4) {
    const uint32_t *f = (const uint32_t *)row;
    int n = tb >> 2;
    for (p = 0; p < n; p++) {
      uint32_t v = f[p];
      if (v != 0 && v != 0xffffffffUL && v != 0xffffUL && v != 0xffff0000UL) solid = 0;
    }
    for (y = 0; y < h; y++) {
      const uint32_t *s = (const uint32_t *)(row + (uint32_t)y * bpl);
      uint32_t *d = (uint32_t *)(sh + (uint32_t)y * bpl);
      for (p = 0; p < n; p++) { uint32_t v = s[p]; d[p] = v; if (v != f[p]) solid = 0; }
    }
  } else {                                /* one plane: one word        */
    unsigned v0 = get16(row);
    if (v0 != 0 && v0 != 0xffff) solid = 0;
    for (y = 0; y < h; y++) {
      const uint8_t *s = row + (uint32_t)y * bpl;
      uint8_t *d = sh + (uint32_t)y * bpl;
      d[0] = s[0]; d[1] = s[1];
      if (get16(s) != v0) solid = 0;
    }
  }
  if (solid) {
    unsigned v = 0;
    for (p = planes - 1; p >= 0; p--) v = v << 1 | (row[2 * p] & 1);
    px[0] = (uint8_t)v;
    return 1;
  }
  return 0;
}

/* convert a tile of the shadow to colour indexes, 16 per line */
static void convert8(uint32_t off, uint8_t *px, int h)
{
  const uint8_t *row = R.shadow + off;
  int planes = R.fb.planes, y, p;
  unsigned bpl = R.fb.bpl;
  (void)y; (void)p;
#ifdef __MINT__
  p2c_tile(row, (long)bpl, planes, h, px);     /* atari/p2c.s */
#else
  {
    const uint8_t *r;
    for (y = 0, r = row; y < h; y++, r += bpl, px += 16) {
      uint32_t a = 0, b = 0, c = 0, d = 0;
      const uint8_t *q = r;
      for (p = 0; p < planes; p++, q += 2) {
        a |= spread[q[0]].hi << p; b |= spread[q[0]].lo << p;
        c |= spread[q[1]].hi << p; d |= spread[q[1]].lo << p;
      }
      put32(px, a); put32(px + 4, b); put32(px + 8, c); put32(px + 12, d);
    }
  }
#endif
}

/* Two colours at most, seen on the bit planes of the shadow, without
 * converting: each plane is all 0, all 1, a mask M or its inverse.
 * c0: colour where M is 0, c1: where M is 1.  First an OR and an AND of
 * each plane's 16 words (most planes are constant), then the planes that
 * vary are compared with the first one. */
static int two8(uint32_t off, int h, unsigned *c0, unsigned *c1, uint16_t *mask)
{
  const uint8_t *row = R.shadow + off, *q, *m0 = NULL;
  unsigned bpl = R.fb.bpl, a = 0, b = 0;
  int planes = R.fb.planes, p, y;
  for (p = 0; p < planes; p++) {
    unsigned or_ = 0, and_ = 0xffff;
    for (y = 0, q = row + 2 * p; y < h; y++, q += bpl) {
      unsigned w = (unsigned)(q[0] << 8 | q[1]);
      or_ |= w; and_ &= w;
    }
    if (!or_) continue;                   /* all 0                      */
    if (and_ == 0xffff) { a |= 1u << p; b |= 1u << p; continue; }   /* all 1 */
    if (!m0) { m0 = row + 2 * p; b |= 1u << p; continue; }          /* M     */
    {
      const uint8_t *r = m0;
      int eq = 1, inv = 1;
      for (y = 0, q = row + 2 * p; y < h && (eq || inv); y++, q += bpl, r += bpl) {
        if (q[0] != r[0] || q[1] != r[1]) eq = 0;
        if ((q[0] ^ r[0]) != 0xff || (q[1] ^ r[1]) != 0xff) inv = 0;
      }
      if (eq) b |= 1u << p;
      else if (inv) a |= 1u << p;
      else return 0;                      /* a third colour             */
    }
  }
  if (!m0) return 0;
  for (y = 0, q = m0; y < h; y++, q += bpl) mask[y] = (uint16_t)(q[0] << 8 | q[1]);
  *c0 = a; *c1 = b;
  return 1;
}

/* runs of 1 bits of a 16-pixel line as Hextile subrects; -1 if too many */
static int runs16(uint8_t *o, unsigned m, int y, int room)
{
  int x = 0, n = 0;
  while (m & 0xffff) {
    int e;
    while (!(m & 0x8000)) { m <<= 1; x++; }
    for (e = x; m & 0x8000; e++) m <<= 1;
    if (2 * (n + 1) > room) return -1;
    o[2 * n] = (uint8_t)(x << 4 | y);
    o[2 * n + 1] = (uint8_t)((e - x - 1) << 4);
    n++;
    x = e;
  }
  return n;
}

/* the pixels of an index tile in the viewer's format */
static unsigned out_pixels(uint8_t *o, const uint8_t *px, int n)
{
  int i;
  unsigned len = 0;
  if (R.bpp == 8) {
    if (!R.truecol) memcpy(o, px, (size_t)n);  /* the server's colour map */
    else for (i = 0; i < n; i++) o[i] = R.xlat8[px[i]];
    return (unsigned)n;
  }
  for (i = 0; i < n; i++) len += put_pixel(o + len, R.xlat[px[i]]);
  return len;
}

/* encode one bit plane tile: one colour, two colours (text: runs on each
 * line), or raw pixels.  No costly analysis: on a Falcon in 256 colours,
 * the processor is the limit, not the network. */
static unsigned enc_tile8(uint8_t *o, int tx, int ty, int h)
{
  uint8_t px[TILE * TILE];
  uint32_t off = (uint32_t)ty * TILE * R.fb.bpl + (uint32_t)tx * R.tbytes;
  unsigned bytes = (unsigned)R.bpp / 8, raw = (unsigned)(16 * h) * bytes, len;
  int n = 16 * h, i;
  if (tile8(off, px, h)) {
    if (R.hextile) { o[0] = 2; return 1 + put_pixel(o + 1, R.xlat[px[0]]); }
    for (i = 1; i < n; i++) px[i] = px[0];
    return out_pixels(o, px, n);
  }
  if (R.hextile) {
    unsigned c0, c1, runs = 0, at;
    uint16_t mask[TILE];
    int y, ones = 0, zeros, flip;
    if (two8(off, h, &c0, &c1, mask)) {
      {                                   /* runs of the rarer colour   */
        static const uint8_t bits4[16] = { 0, 1, 1, 2, 1, 2, 2, 3, 1, 2, 2, 3, 2, 3, 3, 4 };
        for (y = 0; y < h; y++) {
          unsigned m = mask[y];
          ones += bits4[m & 15] + bits4[(m >> 4) & 15] + bits4[(m >> 8) & 15] + bits4[m >> 12];
        }
        zeros = 16 * h - ones;
      }
      flip = zeros < ones;                /* then the runs are of c0    */
      o[0] = 2 | 4 | 8;
      len = 1 + put_pixel(o + 1, R.xlat[flip ? c1 : c0]);
      len += put_pixel(o + len, R.xlat[flip ? c0 : c1]);
      at = len++;
      for (y = 0; y < h; y++) {
        int k = runs16(o + len, flip ? (uint16_t)~mask[y] : mask[y], y, (int)raw - (int)len);
        if (k < 0) goto convert;
        len += 2 * (unsigned)k; runs += (unsigned)k;
      }
      if (runs <= 255 && len < raw) { o[at] = (uint8_t)runs; return len; }
    }
  }
convert:
  convert8(off, px, h);
  if (!R.hextile) return out_pixels(o, px, n);
  o[0] = 1;
  return 1 + out_pixels(o + 1, px, n);
}

/* remember that this tile was sent as it is now */
static void keep_tile(int tx, int ty, int h)
{
  uint32_t off = (uint32_t)ty * TILE * R.fb.bpl + (uint32_t)tx * R.tbytes;
  int y;
  for (y = 0; y < h; y++, off += R.fb.bpl) memcpy(R.shadow + off, R.fb.base + off, (size_t)R.tbytes);
}

/* ------------------------------------------------------- encodings */
/* Raw tile: the pixels, line by line */
static unsigned enc_raw(uint8_t *o, const uint32_t *v, int n)
{
  unsigned len = 0;
  int i;
  for (i = 0; i < n; i++) len += put_pixel(o + len, v[i]);
  return len;
}

/* Hextile tile (RFC 6143 7.7.4): background + coloured rectangles, or Raw */
static unsigned enc_hextile(uint8_t *o, const uint32_t *v, int w, int h)
{
  uint8_t done[TILE * TILE];
  uint32_t bg = v[0], fg = 0, best = 0;
  unsigned len, cnt_at, n = 0, bytes = (unsigned)R.bpp / 8, raw = 1 + (unsigned)(w * h) * bytes;
  int i, j, x, y, colours = 0, mono;
  /* the most frequent value is the background (a few colours at most) */
  {
    uint32_t val[8]; unsigned cnt[8]; int k = 0, m;
    for (i = 0; i < w * h; i++) {
      for (m = 0; m < k && val[m] != v[i]; m++) ;
      if (m == k) { if (k == 8) { colours = 9; break; } val[k] = v[i]; cnt[k++] = 0; }
      cnt[m]++;
    }
    if (!colours) colours = k;
    for (m = 0; m < k; m++) if (cnt[m] > best) { best = cnt[m]; bg = val[m]; }
    if (colours == 2) fg = val[0] == bg ? val[1] : val[0];
  }
  if (colours == 1) { o[0] = 2; return 1 + put_pixel(o + 1, bg); }
  if (colours > 8) goto raw;              /* a picture: Raw is as good */
  mono = colours == 2;
  o[0] = (uint8_t)(2 | 8 | (mono ? 4 : 16));
  len = 1 + put_pixel(o + 1, bg);
  if (mono) len += put_pixel(o + len, fg);
  cnt_at = len++;
  mem_set(done, 0, sizeof(done));
  for (y = 0; y < h; y++)
    for (x = 0; x < w; x++) {
      uint32_t c = v[y * w + x];
      int x2, y2, ok;
      if (done[y * w + x] || c == bg) continue;
      for (x2 = x + 1; x2 < w && !done[y * w + x2] && v[y * w + x2] == c; x2++) ;
      for (y2 = y + 1, ok = 1; y2 < h && ok; y2++) {
        for (i = x; i < x2; i++) if (done[y2 * w + i] || v[y2 * w + i] != c) { ok = 0; break; }
        if (!ok) break;
      }
      for (j = y; j < y2; j++) for (i = x; i < x2; i++) done[j * w + i] = 1;
      if (len + bytes + 2 >= raw || n == 255) goto raw;
      if (!mono) len += put_pixel(o + len, c);
      o[len++] = (uint8_t)(x << 4 | y);
      o[len++] = (uint8_t)((x2 - x - 1) << 4 | (y2 - y - 1));
      n++;
    }
  o[cnt_at] = (uint8_t)n;
  return len;
raw:
  o[0] = 1;
  return 1 + enc_raw(o + 1, v, w * h);
}

/* ------------------------------------------------------------ screen */
/* (re)read the screen geometry; 1 if it changed */
static int screen_check(void)
{
  struct rfb_fb fb;
  uint32_t size;
  if (sys_fb(&fb) || fb.w < TILE || fb.h < TILE || fb.w > MAX_TX * TILE || fb.h > MAX_TY * TILE ||
      (fb.planes != 1 && fb.planes != 2 && fb.planes != 4 && fb.planes != 8 && fb.planes != 16) ||
      (fb.planes <= 8 && fb.w % TILE) || fb.bpl % 4)   /* bit planes: 16 pixels a word */
    return -1;
  if (R.shadow && fb.w == R.fb.w && fb.h == R.fb.h && fb.planes == R.fb.planes && fb.bpl == R.fb.bpl) {
    R.fb.base = fb.base;                  /* the screen may move        */
    return 0;
  }
  size = (uint32_t)fb.bpl * (uint32_t)fb.h;
  if (R.shadow && size > R.shadow_size) { sys_free(R.shadow); R.shadow = NULL; }
  if (!R.shadow) { R.shadow = sys_alloc(size); R.shadow_size = size; }
  if (!R.shadow) return -1;
  R.fb = fb;
  R.tx = (fb.w + TILE - 1) / TILE;
  R.ty = (fb.h + TILE - 1) / TILE;
  R.tbytes = fb.planes == 16 ? 2 * TILE : 2 * fb.planes;
  mark_all();
  R.scan_ty = 0;
  return 1;
}

static int palette_check(void)
{
  uint32_t rgb[256];
  int n;
  if (R.fb.planes > 8) { R.ncolors = 0; return 0; }
  n = sys_palette(rgb);
  if (n > 256) n = 256;
  if (n == R.ncolors && same_words((const uint8_t *)rgb, (const uint8_t *)R.rgb, (unsigned)n * 4)) return 0;
  memcpy(R.rgb, rgb, (size_t)n * 4);
  R.ncolors = n;
  build_xlat();
  if (R.truecol) mark_all();              /* every pixel changes        */
  R.map_sent = 0;
  return 1;
}

/* the tiles under a pointer at (x, y): changed for sure after it moved.
 * The Atari draws its 16 x 16 pointer in screen memory; the hot spot is
 * at the top left (arrow) or near the middle (busy bee, cross). */
static void mark_around(int x, int y)
{
  int tx, ty, x0 = (x - 8) / TILE, y0 = (y - 8) / TILE, x1 = (x + 15) / TILE, y1 = (y + 15) / TILE;
  if (x0 < 0) x0 = 0;
  if (y0 < 0) y0 = 0;
  for (ty = y0; ty <= y1 && ty < R.ty; ty++)
    for (tx = x0; tx <= x1 && tx < R.tx; tx++) { R.dirty[ty][tx] = 1; R.any_dirty = 1; }
}

/* compare a band of tile rows with what was sent: one line in STRIDE,
 * a different one at each pass, so that a change shows within STRIDE
 * passes while reading 1/STRIDE of the screen */
static void scan_step(void)
{
  int band, y, tx;
  unsigned tb = (unsigned)R.tbytes;
  for (band = 0; band < BAND && R.scan_ty < R.ty; band++, R.scan_ty++) {
    int y1 = R.scan_ty * TILE + TILE;
    if (y1 > R.fb.h) y1 = R.fb.h;
    for (y = R.scan_ty * TILE + R.phase; y < y1; y += STRIDE) {
      const uint8_t *l = R.fb.base + (uint32_t)y * R.fb.bpl, *k = R.shadow + (uint32_t)y * R.fb.bpl;
      if (same_words(l, k, R.fb.bpl)) continue;
      for (tx = 0; tx < R.tx; tx++, l += tb, k += tb)
        if (!R.dirty[R.scan_ty][tx] && (tb < 4 ? memcmp(l, k, tb) : !same_words(l, k, tb))) {
          R.dirty[R.scan_ty][tx] = 1; R.pass_changed = 1; R.any_dirty = 1;
        }
    }
  }
}

/* ----------------------------------------------------------- output */
static void send_out(void)
{
  while (R.outpos < R.outlen) {
    unsigned n = tcp_write(R.c, R.out + R.outpos, R.outlen - R.outpos);
    if (!n) break;
    R.outpos += n; R.bytes += n;
  }
  if (R.outpos == R.outlen) R.outpos = R.outlen = 0;
}

/* SetColourMapEntries, in one write: one small segment per colour would
 * cost a third of a second on the Atari */
static void send_colour_map(void)
{
  static uint8_t m[6 + 6 * 256];
  uint8_t *e = m + 6;
  int i;
  m[0] = 1; m[1] = 0; put16(m + 2, 0); put16(m + 4, (uint16_t)R.ncolors);
  for (i = 0; i < R.ncolors; i++, e += 6) {
    uint32_t c = R.rgb[i];
    put16(e, (uint16_t)(((c >> 16) & 255) * 257));
    put16(e + 2, (uint16_t)(((c >> 8) & 255) * 257));
    put16(e + 4, (uint16_t)((c & 255) * 257));
  }
  if (tcp_space(R.c) < (unsigned)(e - m)) return;     /* next time      */
  tcp_write(R.c, m, (unsigned)(e - m));
  R.map_sent = 1;
}

/* count the rectangles of the next update: runs of changed tiles */
static int count_rects(void)
{
  int x, y, n = 0;
  for (y = 0; y < R.ty; y++)
    for (x = 0; x < R.tx; x++)
      if (R.dirty[y][x] && (!R.hextile || x == 0 || !R.dirty[y][x - 1])) n++;
  return n;
}

/* the next rectangle: from (fx, fy) on, a changed tile and, with
 * Hextile, the changed tiles that follow it on the same row */
static int find_rect(void)
{
  int x = R.fx, y = R.fy;
  for (; y < R.ty; y++, x = 0)
    for (; x < R.tx; x++)
      if (R.dirty[y][x]) {
        int e = x + 1;
        if (R.hextile) while (e < R.tx && R.dirty[y][e]) e++;
        R.rx = x; R.ry = y; R.rw = e - x;
        R.fx = e; R.fy = y;
        return 1;
      }
  return 0;
}

static void apply_pixel_format(const uint8_t *p);

static void start_update(void)
{
  int n;
  if (R.pf_pending) { apply_pixel_format(R.pf_new); R.pf_pending = 0; }
  if (R.resized) {                        /* the screen changed size    */
    uint8_t h[16];
    h[0] = 0; h[1] = 0; put16(h + 2, 1);
    put16(h + 4, 0); put16(h + 6, 0); put16(h + 8, (uint16_t)R.fb.w); put16(h + 10, (uint16_t)R.fb.h);
    put32(h + 12, (uint32_t)-223);
    tcp_write(R.c, h, 16);
    R.resized = 0; R.want = 0; R.updates++;
    return;
  }
  if (R.full) { mark_all(); R.full = 0; }
  if (!R.any_dirty) return;               /* nothing changed: no need to count */
  n = count_rects();
  if (!n) { R.any_dirty = 0; return; }    /* wait for a change          */
  if (n > 65535) n = 65535;
  R.out[0] = 0; R.out[1] = 0; put16(R.out + 2, (uint16_t)n);
  R.outlen = 4; R.outpos = 0;
  R.nrect = (uint16_t)n; R.rect_i = 0;
  R.fx = R.fy = 0; R.in_rect = 0; R.all_coded = 0; R.ready = 0;
  R.sending = 1; R.want = 0;
}

/* Encode tiles into R.out until it is nearly full, then hand it to TCP:
 * one write per few tiles, so the segments are full.  The tiles to send do
 * not change meanwhile: the screen is not compared while sending. */
static void continue_update(void)
{
  uint32_t val[TILE * TILE];
  int w, h;
  while (R.sending) {
    if (R.ready) {                        /* R.out is complete: to TCP  */
      send_out();
      if (R.outlen) return;               /* TCP buffer full: wait      */
      R.ready = 0;
    }
    if (R.all_coded) { R.sending = 0; R.updates++; return; }
    R.ready = 1;
    while (R.outlen + TILE_MAX <= OUT_MAX) {
      if (!R.in_rect) {
        int pw, ph;
        uint8_t *o = R.out + R.outlen;
        if (R.rect_i >= R.nrect || !find_rect()) { R.all_coded = 1; break; }
        pw = R.rw * TILE; ph = TILE;
        if (R.rx * TILE + pw > R.fb.w) pw = R.fb.w - R.rx * TILE;
        if (R.ry * TILE + ph > R.fb.h) ph = R.fb.h - R.ry * TILE;
        put16(o, (uint16_t)(R.rx * TILE)); put16(o + 2, (uint16_t)(R.ry * TILE));
        put16(o + 4, (uint16_t)pw); put16(o + 6, (uint16_t)ph);
        put32(o + 8, R.hextile ? 5 : 0);
        R.outlen += 12;
        R.in_rect = 1; R.tile_i = 0;
      }
      if (R.fb.planes <= 8) {             /* copies the tile to the shadow */
        h = R.fb.h - R.ry * TILE;
        if (h > TILE) h = TILE;
        R.outlen += enc_tile8(R.out + R.outlen, R.rx + R.tile_i, R.ry, h);
      } else {
        read_tile(R.rx + R.tile_i, R.ry, val, &w, &h);
        R.outlen += R.hextile ? enc_hextile(R.out + R.outlen, val, w, h) : enc_raw(R.out + R.outlen, val, w * h);
        keep_tile(R.rx + R.tile_i, R.ry, h);
      }
      R.dirty[R.ry][R.rx + R.tile_i] = 0;
      if (++R.tile_i >= R.rw) { R.in_rect = 0; R.rect_i++; }
    }
  }
}

/* --------------------------------------------------------- messages */
static void apply_pixel_format(const uint8_t *p)
{
  R.bpp = p[0];
  if (R.bpp != 8 && R.bpp != 16 && R.bpp != 32) R.bpp = 32;   /* refuse oddities */
  R.bigend = p[2] != 0;
  R.truecol = p[3] != 0;
  R.rmax = get16(p + 4); R.gmax = get16(p + 6); R.bmax = get16(p + 8);
  R.rsh = p[10]; R.gsh = p[11]; R.bsh = p[12];
  if (!R.truecol && R.bpp != 8) { R.truecol = 1; R.rmax = R.gmax = R.bmax = 255; R.rsh = 16; R.gsh = 8; R.bsh = 0; }
  build_xlat();
  R.map_sent = 0;
  mark_all();
}

static void server_init(void)
{
  uint8_t s[24 + 120];
  static const char name[] = "Atari (XNETFTP)";
  unsigned n = sizeof(name) - 1;
  put16(s, (uint16_t)R.fb.w); put16(s + 2, (uint16_t)R.fb.h);
  mem_set(s + 4, 0, 16);
  if (R.fb.planes == 16) {                /* RGB565, big-endian          */
    s[4] = 16; s[5] = 16; s[6] = 1; s[7] = 1;
    put16(s + 8, 31); put16(s + 10, 63); put16(s + 12, 31);
    s[14] = 11; s[15] = 5; s[16] = 0;
  } else {                                /* 8 bits, colour map          */
    s[4] = 8; s[5] = 8;
  }
  apply_pixel_format(s + 4);
  put32(s + 20, n);
  memcpy(s + 24, name, n);
  tcp_write(R.c, s, 24 + n);
}

/* how many bytes the message at the head of the input needs (0: unknown yet) */
static unsigned need(void)
{
  switch (R.in[0]) {
  case 0: return 20;
  case 2: return 4;                       /* then the entries, one by one */
  case 3: return 10;
  case 4: return 8;
  case 5: return 6;
  case 6: return 8;
  default: return 1;
  }
}

/* Viewer keys.  Shift+Insert or Ctrl+Alt+V types the text copied on the
 * PC, one key at a time once the Atari has read the previous one (the AES
 * keeps only a few keys), after the modifiers are let go.  Any other key
 * stops it. */
static void key_event(uint32_t ks, int down)
{
  int bit = 0;
  switch (ks) {
  case 0xffe1: case 0xffe2: bit = 1; break;                       /* Shift   */
  case 0xffe3: case 0xffe4: bit = 2; break;                       /* Control */
  case 0xffe7: case 0xffe8: case 0xffe9: case 0xffea: bit = 4; break;   /* Alt */
  }
  if (bit) {
    unsigned i;
    if (down) R.mods |= bit; else R.mods &= ~bit;
    for (i = 0; i < R.mod_up_n; i++)      /* pressed again: not released */
      if (R.mod_up[i] == ks) R.mod_up[i] = R.mod_up[--R.mod_up_n];
    /* a quick Ctrl+N: the program may look at Control when it reads the
     * key, so Control is let go only once the key has been read */
    if (!down && R.mod_up_n < 4 && (!sys_key_room() || sys_ms() - R.key_at < MOD_MS)) {
      R.mod_up[R.mod_up_n++] = ks;
      return;
    }
    sys_key(ks, down);
    return;
  }
  if (ks == 'V') ks = 'v';
  if ((ks == 0xffff || ks == 0xff9f) && (R.mods & 6) == 6) {   /* Ctrl+Alt+Del */
    if (down) R.reboot_at = sys_ms() | 1;
    return;
  }
  if (R.clip_held && ks == R.clip_held) { /* its repeats and release     */
    if (down) R.held_until = sys_ms() + HELD_MS; else R.clip_held = 0;
    return;
  }
  if (down && ((ks == 0xff63 && R.mods == 1) || (ks == 'v' && R.mods == 6))) {
    R.clip_held = ks;
    R.held_until = sys_ms() + HELD_MS;
    R.clip_i = 0;
    R.clip_on = R.clip_n > 0;
    R.clip_next = sys_ms();
    return;
  }
  if (R.clip_on) { if (down) R.clip_on = 0; return; }
  if (down) R.key_at = sys_ms();
  sys_key(ks, down);
}

static void mod_step(uint32_t now)
{
  if (R.mod_up_n && sys_key_room() && now - R.key_at >= MOD_MS)
    while (R.mod_up_n) sys_key(R.mod_up[--R.mod_up_n], 0);
}

static void paste_step(uint32_t now)
{
  uint8_t ch;
  uint32_t ks;
  if (R.clip_held && (int32_t)(now - R.held_until) >= 0) R.clip_held = 0;
  if (!R.clip_on || R.clip_held || R.mods || R.mod_up_n || (int32_t)(now - R.clip_next) < 0 || !sys_key_room()) return;
  while (R.clip_i < R.clip_n && (R.clip[R.clip_i] == 13 || !R.clip[R.clip_i])) R.clip_i++;
  if (R.clip_i >= R.clip_n) { R.clip_on = 0; return; }
  ch = R.clip[R.clip_i++];
  ks = ch == 10 ? 0xff0d : ch == 9 ? 0xff09 : ch;
  sys_key(ks, 1);
  sys_key(ks, 0);
  R.clip_next = now + (ch == 10 ? LINE_MS : KEY_MS);
}

static void pq_push(int x, int y, int m)
{
  if (R.pq_n == PQ) {                     /* full: a move replaces a move */
    int before = R.pq_n > 1 ? R.pq[R.pq_n - 2].m : R.p_applied;
    if (R.pq[R.pq_n - 1].m == m && before == m) R.pq_n--;
    else { sys_pointer(R.pq[0].x, R.pq[0].y, R.pq[0].m); R.p_applied = R.pq[0].m;
           memmove(R.pq, R.pq + 1, --R.pq_n * sizeof R.pq[0]); }
  }
  R.pq[R.pq_n].x = (int16_t)x; R.pq[R.pq_n].y = (int16_t)y; R.pq[R.pq_n].m = (uint8_t)m;
  R.pq_n++;
}

static void pointer_step(uint32_t now)
{
  while (R.pq_n) {
    int m = R.pq[0].m, change = (m ^ R.p_applied) & 7;
    if (change && R.p_changed && now - R.p_change_at < BTN_GAP) break;
    sys_pointer(R.pq[0].x, R.pq[0].y, m);
    if (change) { R.p_change_at = now; R.p_changed = 1; }
    R.p_applied = m;
    memmove(R.pq, R.pq + 1, --R.pq_n * sizeof R.pq[0]);
  }
}

/* Viewer pointer.  The Atari takes a double click only when the two
 * presses come within about 0.2 s; a PC allows 0.5 s.  A second left press
 * on the same spot that comes later than that is given a quick click just
 * before it: the Atari then sees the double click the user meant. */
static void pointer_event(int x, int y, int m)
{
  uint32_t now = sys_ms();
  if ((m & 1) && !(R.p_last & 1)) {
    uint32_t since = now - R.p_press_at;
    int dx = x - R.p_press_x, dy = y - R.p_press_y;
    if (R.p_press_at && !R.p_twice && since > DCLICK_ATARI && since <= DCLICK_PC &&
        dx >= -DCLICK_NEAR && dx <= DCLICK_NEAR && dy >= -DCLICK_NEAR && dy <= DCLICK_NEAR) {
      pq_push(x, y, m);
      pq_push(x, y, m & ~1);
      R.p_twice = 1;
    } else R.p_twice = 0;
    R.p_press_at = now | 1; R.p_press_x = x; R.p_press_y = y;
  }
  R.p_last = m;
  pq_push(x, y, m);
  pointer_step(now);
}

static void message(void)
{
  uint8_t *p = R.in;
  switch (p[0]) {
  case 0:                                 /* applied at the next update */
    memcpy(R.pf_new, p + 4, 16);
    if (R.sending) R.pf_pending = 1; else apply_pixel_format(R.pf_new);
    break;
  case 2:                                 /* the entries follow: recv_cb */
    R.hextile = 0; R.desksize = 0;
    R.encs = get16(p + 2);
    break;
  case 3:
    R.want = 1;
    if (!p[1]) R.full = 1;
    break;
  case 4: key_event(get32(p + 4), p[1]); R.active_until = sys_ms() + ACTIVE_FOR; break;
  case 5:
    R.px0 = R.px1; R.py0 = R.py1;
    R.px1 = get16(p + 2); R.py1 = get16(p + 4);
    pointer_event(R.px1, R.py1, p[1]);
    R.active_until = sys_ms() + ACTIVE_FOR;
    R.hint_at = (sys_ms() + HINT_MS) | 1;
    break;
  case 6: {
    uint32_t n = get32(p + 4);
    if (n & 0x80000000UL) R.skip = (uint32_t)-(int32_t)n;   /* extended format: ignored */
    else { R.cut = n; R.clip_n = 0; R.clip_on = 0; }
    break;
  }
  default: tcp_close(R.c); R.state = R_NONE; break;
  }
}

static void recv_cb(tcp_conn *c, const uint8_t *d, unsigned len)
{
  if (c != R.c) return;
  while (len) {
    unsigned n;
    if (R.skip) {                         /* extended cut text: ignored  */
      n = len < R.skip ? len : (unsigned)R.skip;
      d += n; len -= n; R.skip -= n;
      continue;
    }
    if (R.cut) {                          /* cut text: kept, the end dropped */
      n = len < R.cut ? len : (unsigned)R.cut;
      R.cut -= n;
      while (n--) { if (R.clip_n < CLIP_MAX) R.clip[R.clip_n++] = *d; d++; len--; }
      continue;
    }
    if (R.encs) {                         /* SetEncodings: 4 bytes each, */
      R.in[R.inlen++] = *d++; len--;      /* any number of them          */
      if (R.inlen == 4) {
        int32_t e = (int32_t)get32(R.in);
        if (e == 5) R.hextile = 1;
        if (e == -223) R.desksize = 1;
        R.inlen = 0; R.encs--;
      }
      continue;
    }
    R.in[R.inlen++] = *d++; len--;
    switch (R.state) {
    case R_VERSION:                       /* "RFB 003.00x\n"             */
      if (R.inlen < 12) continue;
      R.minor = (R.in[10] - '0');
      if (memcmp(R.in, "RFB 003.", 8) || R.minor < 3) { tcp_close(c); R.state = R_NONE; return; }
      if (R.minor >= 7) {
        static const uint8_t types[2] = { 1, 1 };     /* one type: None */
        tcp_write(c, types, 2);
        R.state = R_SECURITY;
      } else {
        static const uint8_t none[4] = { 0, 0, 0, 1 };
        tcp_write(c, none, 4);
        R.state = R_INIT;
      }
      R.inlen = 0;
      break;
    case R_SECURITY:                      /* the viewer chose None       */
      if (R.in[0] != 1) { tcp_close(c); R.state = R_NONE; return; }
      if (R.minor >= 8) { static const uint8_t ok[4] = { 0, 0, 0, 0 }; tcp_write(c, ok, 4); }
      R.state = R_INIT; R.inlen = 0;
      break;
    case R_INIT:                          /* ClientInit: shared flag     */
      R.inlen = 0;
      if (screen_check() < 0) { tcp_close(c); R.state = R_NONE; return; }
      palette_check();
      server_init();
      R.state = R_NORMAL;
      R.active_until = sys_ms() + ACTIVE_FOR;
      break;
    case R_NORMAL:
      if (R.inlen < need()) continue;
      message();
      R.inlen = 0;
      break;
    default:
      R.inlen = 0;
      return;
    }
    tcp_flush(c);
  }
}

static void sent_cb(tcp_conn *c) { if (c == R.c && R.sending) continue_update(); }
static void peer_closed_cb(tcp_conn *c) { tcp_close(c); }
static void closed_cb(tcp_conn *c, int error) { (void)error; if (c == R.c) reset(); }
static const struct tcp_cb rfb_cb = { recv_cb, sent_cb, peer_closed_cb, closed_cb };

/* forget the viewer (the memory is kept for the next one) */
static void reset(void)
{
  if (R.state != R_NONE || R.c) sys_input_release();
  R.c = NULL;
  R.state = R_NONE;
  R.inlen = 0; R.skip = 0; R.encs = 0; R.cut = 0;
  R.mods = 0; R.clip_on = 0; R.clip_held = 0;
  R.mod_up_n = 0;
  R.pq_n = 0; R.p_applied = R.p_last = R.p_changed = R.p_twice = 0; R.p_press_at = 0;
  R.want = R.full = R.sending = R.in_rect = R.pf_pending = R.ready = 0;
  R.outlen = R.outpos = 0;
  R.ncolors = -1;
}

static int accept_cb(tcp_conn *c, void *arg)
{
  static const char version[] = "RFB 003.008\n";
  (void)arg;
  if (R.c) { tcp_abort(R.c); reset(); }   /* the new viewer wins         */
  R.c = c;
  R.ip = c->rip;
  R.state = R_VERSION;
  R.hextile = R.desksize = R.resized = 0;
  R.updates = R.bytes = 0;
  c->cb = &rfb_cb;
  tcp_write(c, version, 12);
  tcp_flush(c);
  return 1;
}

/* -------------------------------------------------------------- api */
int rfb_start(uint16_t port)
{
  uint8_t *keep = R.shadow;
  uint32_t keep_size = R.shadow_size;
  mem_set(&R, 0, sizeof(R));
  R.shadow = keep; R.shadow_size = keep_size;
  R.ncolors = -1;
  if (!spread[1].lo) spread_init();
  listener = tcp_listen(port ? port : RFB_PORT, 1, 0, 0, accept_cb, NULL);
  return listener ? 0 : -1;
}

void rfb_stop(void)
{
  if (R.c) { tcp_abort(R.c); reset(); }
  if (listener) tcp_unlisten(listener);
  listener = NULL;
  if (R.shadow) sys_free(R.shadow);
  R.shadow = NULL; R.shadow_size = 0;
}

int rfb_poll(void)
{
  uint32_t now = sys_ms();
  int busy;
  if (!R.c || R.state != R_NORMAL) return 0;
  busy = (int32_t)(R.active_until - now) > 0;
  mod_step(now);
  paste_step(now);
  pointer_step(now);
  if (R.sending) { continue_update(); tcp_flush(R.c); if (R.sending) return 1; }
  if ((int32_t)(now - R.next_step) >= 0) {
    if (R.scan_ty == 0) {                 /* a new pass                 */
      int r = screen_check();
      if (r < 0) { tcp_close(R.c); return 0; }
      if (r > 0) {
        if (!R.desksize) { tcp_close(R.c); return 0; }   /* the viewer cannot follow */
        R.resized = 1;
      }
      palette_check();
      R.pass_changed = 0;
      R.pass_cost = 0;
    }
    {
      uint32_t ts = sys_ms();
      scan_step();
      R.pass_cost += sys_ms() - ts;
    }
    if (R.scan_ty >= R.ty) {              /* pass done: rest in proportion to its cost */
      uint32_t gap = busy ? ACTIVE_X * R.pass_cost : IDLE_X * R.pass_cost;
      if (gap < (busy ? ACTIVE_MS : IDLE_MS)) gap = busy ? ACTIVE_MS : IDLE_MS;
      R.scan_ty = 0;
      R.phase = (R.phase + 3) % STRIDE;   /* 0 3 6 1 4 7 2 5            */
      R.next_step = sys_ms() + gap;
    } else
      R.next_step = sys_ms() + STEP_MS;
  }
  if (R.hint_at && (int32_t)(now - R.hint_at) >= 0 && !R.sending) {
    mark_around(R.px0, R.py0);            /* where the pointer was ...  */
    mark_around(R.px1, R.py1);            /* ... and where it is drawn  */
    R.hint_at = 0;
  }
  if (R.want && !R.sending) {
    if (!R.truecol && R.fb.planes <= 8 && !R.map_sent && R.ncolors > 0) {
      send_colour_map();
      if (!R.map_sent) return 1;          /* no room yet: colours first */
    }
    start_update();
    if (R.sending) continue_update();
    tcp_flush(R.c);
  }
  return R.sending;                       /* only an update in flight */
}

int rfb_reboot_due(void)
{
  if (!R.reboot_at || sys_ms() - R.reboot_at < 300) return 0;
  R.reboot_at = 0;                        /* once: the caller decides  */
  return 1;
}

void rfb_status(struct rfb_status *st)
{
  st->client = R.c && R.state == R_NORMAL;
  st->ip = R.ip;
  st->updates = R.updates;
  st->bytes = R.bytes;
}
