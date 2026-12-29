/*
 * XNETFTP - a fake Atari screen for the VNC server on a PC (main_host -v).
 *
 * The picture is known by the tests (host/test_vnc.py): a pattern of
 * colours, and a 20 x 20 box of colour 1 where the pointer is.  Planes 1, 2,
 * 4, 8 are stored as on the Atari (interleaved bit planes), 16 as RGB565.
 *
 * Copyright (c) 2026 Haltero / Abstract.  MIT licence, see LICENSE.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../src/rfb.h"

static uint8_t *screen;
static int W = 640, H = 400, P = 4;
static unsigned BPL;
static int px = -1, py = -1;
static FILE *events;

/* the colour value at a point, without the box */
static unsigned pattern(int x, int y)
{
  if (y >= H - 48) return P == 16 ? 0x07e0 : (unsigned)(2 % (1 << P));   /* a plain band */
  if (y >= H - 96 && P <= 8) {          /* "text": two colours differing on several planes */
    unsigned fg = P >= 4 ? 10 : P == 2 ? 2 : 1, bg = P >= 4 ? 5 : P == 2 ? 1 : 0;
    if (P == 8) { fg = 0xa6; bg = 0x59; }
    return (x * 7 + y * 3) % 5 == 0 ? fg : bg;
  }
  if (P == 16) return (unsigned)(((x * 31 / W) << 11) | ((y * 63 / H) << 5) | (((x + y) / 16) & 31));
  return (unsigned)((x / 8 + y / 8 * 3) % (1 << P));
}

static unsigned value(int x, int y)
{
  if (px >= 0 && x >= px && x < px + 20 && y >= py && y < py + 20) return P == 16 ? 0xF800 : 1;
  return pattern(x, y);
}

static void plot(int x, int y, unsigned v)
{
  uint8_t *row = screen + (unsigned)y * BPL;
  if (P == 16) { row[2 * x] = (uint8_t)(v >> 8); row[2 * x + 1] = (uint8_t)v; return; }
  {
    uint8_t *w = row + (x / 16) * 2 * P;
    unsigned bit = 15 - (unsigned)(x % 16), p;
    for (p = 0; p < (unsigned)P; p++) {
      unsigned word = (unsigned)(w[2 * p] << 8 | w[2 * p + 1]);
      word = (v >> p & 1) ? word | (1u << bit) : word & ~(1u << bit);
      w[2 * p] = (uint8_t)(word >> 8); w[2 * p + 1] = (uint8_t)word;
    }
  }
}

static void draw_area(int x0, int y0, int w, int h)
{
  int x, y;
  for (y = y0; y < y0 + h; y++)
    for (x = x0; x < x0 + w; x++)
      if (x >= 0 && y >= 0 && x < W && y < H) plot(x, y, value(x, y));
}

void fb_fake_init(int planes, const char *event_file)
{
  P = planes;
  if (P == 1) { W = 640; H = 400; }
  else if (P == 2) { W = 640; H = 200; }
  else if (P == 8 || P == 16) { W = 640; H = 480; }
  BPL = P == 16 ? (unsigned)W * 2 : (unsigned)W / 8 * (unsigned)P;
  screen = calloc(BPL, (size_t)H);
  draw_area(0, 0, W, H);
  if (event_file) events = fopen(event_file, "w");
}

int sys_fb(struct rfb_fb *fb)
{
  fb->base = screen; fb->w = W; fb->h = H; fb->planes = P; fb->bpl = BPL;
  return screen ? 0 : -1;
}

int sys_palette(uint32_t *rgb)
{
  int i, n = 1 << P;
  for (i = 0; i < n; i++)
    rgb[i] = (uint32_t)((i * 37 + 11) & 255) << 16 | (uint32_t)((i * 91 + 7) & 255) << 8 | (uint32_t)((i * 53 + 200) & 255);
  return n;
}

void sys_pointer(int x, int y, int mask)
{
  int ox = px, oy = py;
  px = x; py = y;
  if (ox >= 0) draw_area(ox, oy, 20, 20);
  draw_area(px, py, 20, 20);
  if (events) { fprintf(events, "pointer %d %d %d\n", x, y, mask); fflush(events); }
}

void sys_key(uint32_t keysym, int down)
{
  if (events) { fprintf(events, "key %lx %d\n", (unsigned long)keysym, down); fflush(events); }
}

int sys_key_room(void) { return 1; }

void fb_fake_note(const char *what)
{
  if (events) { fprintf(events, "%s\n", what); fflush(events); }
}

void sys_input_release(void)
{
  if (events) { fprintf(events, "release\n"); fflush(events); }
}

void *sys_alloc(uint32_t size) { return malloc(size); }
void sys_free(void *p) { free(p); }
