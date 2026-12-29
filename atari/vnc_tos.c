/*
 * XNETFTP - the Atari side of the VNC server: screen, palette, mouse and
 * keyboard.  Called from the network slice, in supervisor mode.
 *
 * Copyright (c) 2026 Haltero / Abstract.  MIT licence, see LICENSE.
 *
 * Mouse: IKBD relative packets are given to the system mouse handler, as
 * if the mouse had moved, until the pointer is where the viewer wants it.
 * Keyboard: the key goes into the keyboard buffer (scan code found in the
 * system key tables), and Shift / Control / Alternate into the shift
 * state; only the bits the viewer set are cleared when it goes.
 */
#include <string.h>
#include <osbind.h>
#include <mint/falcon.h>
#include "../src/rfb.h"
#include "vnc_tos.h"

typedef struct { void *ibuf; short ibufsiz, ibufhd, ibuftl, ibuflow, ibufhi; } io_rec;
typedef struct { unsigned char *unshift, *shift, *caps; } key_tab;

static short *la;                         /* Line-A variables            */
static long vdo;                          /* _VDO cookie                 */
static _KBDVECS *kbdv;                    /* the handler is read at each call: */
                                          /* a program may hook it later  */
static io_rec *kbd;
static key_tab *keys;
static unsigned char *kbshift;
static int buttons;                       /* IKBD bits: 2 left, 1 right  */
static int held;                          /* shift bits set by the viewer */

#define GCURX  la[-0x25a / 2]
#define GCURY  la[-0x258 / 2]

static short *linea_init(void)
{
  short *a;
  __asm__ volatile (".dc.w 0xa000\n\tmove.l a0,%0" : "=g"(a) : : "d0", "d1", "d2", "a0", "a1", "a2", "cc", "memory");
  return a;
}

/* user mode, at the start of the accessory */
void vnc_tos_init(void)
{
  la = linea_init();
  kbdv = (_KBDVECS *)Kbdvbase();
  kbd = (io_rec *)Iorec(1);
  keys = (key_tab *)Keytbl(-1L, -1L, -1L);
}

/* supervisor mode (cookie jar, system header) */
long vnc_tos_init_super(void)
{
  long *jar = *(long **)0x5a0;
  unsigned char *os = *(unsigned char **)0x4f2;
  if (jar) for (; jar[0]; jar += 2) if (jar[0] == 0x5f56444fL) vdo = jar[1];   /* _VDO */
  os = *(unsigned char **)(os + 8);       /* the ROM header              */
  if (*(unsigned short *)(os + 2) >= 0x0102) kbshift = *(unsigned char **)(os + 0x24);
  return 0;
}

/* ------------------------------------------------------------- screen */
int sys_fb(struct rfb_fb *fb)
{
  if (!la) return -1;
  fb->planes = la[0];
  fb->w = la[-6];                          /* V_REZ_HZ  */
  fb->h = la[-2];                          /* V_REZ_VT  */
  fb->bpl = (unsigned)la[-1];              /* BYTES_LIN */
  fb->base = (const uint8_t *)Physbase();
  return 0;
}

/* colour register to 0xRRGGBB.  ST: 3 bits a component; STE: 4 bits with
 * the lowest one on top; TT: 4 bits in order */
static uint32_t rgb12(unsigned c, int machine)
{
  unsigned r = (c >> 8) & 15, g = (c >> 4) & 15, b = c & 15;
  if (machine == 1) { r = (r & 7) << 1 | r >> 3; g = (g & 7) << 1 | g >> 3; b = (b & 7) << 1 | b >> 3; }
  else if (machine == 0) { r = (r & 7) << 1 | (r & 7) >> 2; g = (g & 7) << 1 | (g & 7) >> 2; b = (b & 7) << 1 | (b & 7) >> 2; }
  return (uint32_t)(r * 17) << 16 | (uint32_t)(g * 17) << 8 | (uint32_t)(b * 17);
}

int sys_palette(uint32_t *rgb)
{
  int i, n = 1 << (la[0] > 8 ? 8 : la[0]);
  int machine = (int)(vdo >> 16);          /* 0 ST, 1 STE, 2 TT, 3 Falcon */
  if (machine >= 3) {
    VgetRGB(0, n, (long *)rgb);
    for (i = 0; i < n; i++) rgb[i] &= 0xffffffUL;
  } else if (machine == 2 && n > 16) {     /* TT, 256 colours            */
    static short pal[256];
    EgetPalette(0, n, pal);
    for (i = 0; i < n; i++) rgb[i] = rgb12((unsigned)pal[i], 2);
  } else if (n == 2 && machine < 2) {      /* ST high: bit 0 of colour 0 inverts */
    int inv = !(Setcolor(0, -1) & 1);
    rgb[0] = inv ? 0 : 0xffffffUL; rgb[1] = inv ? 0xffffffUL : 0;
  } else
    for (i = 0; i < n; i++) rgb[i] = rgb12((unsigned)Setcolor((short)i, -1), machine > 2 ? 2 : machine);
  return n;
}

/* -------------------------------------------------------------- mouse */
static void mouse_packet(int dx, int dy)
{
  signed char pk[3];
  pk[0] = (signed char)(0xf8 | buttons);
  pk[1] = (signed char)dx; pk[2] = (signed char)dy;
  __asm__ volatile (
    "move.w sr,-(sp)\n\t"
    "ori.w #0x0700,sr\n\t"                /* as from the IKBD interrupt */
    "move.l %0,a0\n\t"
    "move.l a0,-(sp)\n\t"
    "jsr (%1)\n\t"
    "addq.l #4,sp\n\t"
    "move.w (sp)+,sr"
    : : "g"(pk), "a"(kbdv->mousevec) : "d0", "d1", "d2", "a0", "a1", "a2", "cc", "memory");
}

void sys_pointer(int x, int y, int mask)
{
  int b = (mask & 1 ? 2 : 0) | (mask & 4 ? 1 : 0), steps;
  if (!kbdv || !kbdv->mousevec) return;
  for (steps = 0; steps < 32; steps++) {
    int cx = GCURX, cy = GCURY, dx = x - cx, dy = y - cy;
    if (!dx && !dy) break;
    if (dx > 120) dx = 120;
    if (dx < -120) dx = -120;
    if (dy > 120) dy = 120;
    if (dy < -120) dy = -120;
    mouse_packet(dx, dy);
    if (GCURX == cx && GCURY == cy) break;  /* held at the screen edge  */
  }
  if (b != buttons) { buttons = b; mouse_packet(0, 0); }
}

/* ----------------------------------------------------------- keyboard */
static void put_key(unsigned long code)
{
  short tl;
  if (!kbd) return;
  __asm__ volatile ("move.w sr,-(sp)\n\tori.w #0x0700,sr" ::: "cc", "memory");
  tl = (short)(kbd->ibuftl + 4);
  if (tl >= kbd->ibufsiz) tl = 0;
  if (tl != kbd->ibufhd) { *(unsigned long *)((char *)kbd->ibuf + tl) = code; kbd->ibuftl = tl; }
  __asm__ volatile ("move.w (sp)+,sr" ::: "cc", "memory");
}

/* Latin-1 to the Atari character set (the accented letters that differ) */
static unsigned char atari_char(uint32_t c)
{
  static const unsigned char tab[][2] = {
    {0xe0, 0x85}, {0xe2, 0x83}, {0xe4, 0x84}, {0xe5, 0x86}, {0xe7, 0x87}, {0xe8, 0x8a}, {0xe9, 0x82},
    {0xea, 0x88}, {0xeb, 0x89}, {0xee, 0x8c}, {0xef, 0x8b}, {0xf1, 0xa4}, {0xf4, 0x93}, {0xf6, 0x94},
    {0xf9, 0x97}, {0xfb, 0x96}, {0xfc, 0x81}, {0xc4, 0x8e}, {0xc5, 0x8f}, {0xc7, 0x80}, {0xc9, 0x90},
    {0xd1, 0xa5}, {0xd6, 0x99}, {0xdc, 0x9a}, {0xdf, 0x9e}, {0xa3, 0x9c}, {0xa7, 0xdd}, {0xb0, 0xf8},
    {0xb2, 0xfd}, {0xb5, 0xe6}, {0xa8, 0xb9}, {0xb4, 0xba}, {0xa1, 0xad}, {0xbf, 0xa8}, {0xab, 0xae},
    {0xbb, 0xaf}, {0xa2, 0x9b}, {0xa5, 0x9d}
  };
  unsigned i;
  if (c < 0x80) return (unsigned char)c;
  for (i = 0; i < sizeof(tab) / sizeof(tab[0]); i++) if (tab[i][0] == c) return tab[i][1];
  return 0;
}

static int scan_of(unsigned char ch)
{
  int i;
  unsigned char lo = ch >= 'A' && ch <= 'Z' ? (unsigned char)(ch + 32) : ch;
  if (!keys) return 0;
  for (i = 1; i < 128; i++) if (keys->unshift[i] == lo || keys->unshift[i] == ch) return i;
  for (i = 1; i < 128; i++) if (keys->shift[i] == ch) return i;
  for (i = 1; i < 128; i++) if (keys->caps[i] == ch) return i;
  return 0;
}

void sys_key(uint32_t ks, int down)
{
  int bit = -1, scan = 0, ascii = 0;
  switch (ks) {                           /* shift state bits           */
  case 0xffe1: bit = 1; break;            /* left Shift                 */
  case 0xffe2: bit = 0; break;            /* right Shift                */
  case 0xffe3: case 0xffe4: bit = 2; break;               /* Control    */
  case 0xffe7: case 0xffe8: case 0xffe9: case 0xffea: bit = 3; break;   /* Alternate */
  case 0xfe03: return;                    /* AltGr: the character comes composed */
  }
  if (bit >= 0) {
    if (down) held |= 1 << bit; else held &= ~(1 << bit);
    if (kbshift) { if (down) *kbshift |= (unsigned char)(1 << bit); else *kbshift &= (unsigned char)~(1 << bit); }
    return;
  }
  if (!down) return;
  switch (ks) {
  case 0xff0d: scan = 0x1c; ascii = 13; break;   /* Return     */
  case 0xff8d: scan = 0x72; ascii = 13; break;   /* Enter      */
  case 0xff08: scan = 0x0e; ascii = 8; break;    /* Backspace  */
  case 0xff09: scan = 0x0f; ascii = 9; break;    /* Tab        */
  case 0xff1b: scan = 0x01; ascii = 27; break;   /* Esc        */
  case 0xffff: scan = 0x53; ascii = 127; break;  /* Delete     */
  case 0xff52: scan = 0x48; break;               /* up         */
  case 0xff54: scan = 0x50; break;               /* down       */
  case 0xff51: scan = 0x4b; break;               /* left       */
  case 0xff53: scan = 0x4d; break;               /* right      */
  case 0xff50: scan = 0x47; break;               /* Home (Clr Home) */
  case 0xff63: scan = 0x52; break;               /* Insert     */
  case 0xffc8: scan = 0x61; break;               /* F11 = Undo */
  case 0xffc9: case 0xff6a: scan = 0x62; break;  /* F12 = Help */
  default:
    if (ks >= 0xffbe && ks <= 0xffc7) { scan = 0x3b + (int)(ks - 0xffbe); break; }   /* F1-F10 */
    if (ks < 0x100) {
      unsigned char ch = atari_char(ks);
      if (!ch) return;
      scan = scan_of(ch);
      ascii = ch;
      if ((held & 4) && !(held & 8)) ascii = ch & 0x1f;         /* Control */
      else if ((held & 8) && !(held & 4)) ascii = 0;            /* Alternate: scan code only */
    } else return;
  }
  put_key((unsigned long)(held & 15) << 24 | (unsigned long)scan << 16 | (unsigned)ascii);
}

/* 1 when the keyboard buffer is empty: the previous key was read */
int sys_key_room(void)
{
  return !kbd || kbd->ibufhd == kbd->ibuftl;
}

void sys_input_release(void)
{
  if (kbshift && held) *kbshift &= (unsigned char)~held;
  held = 0;
  if (buttons && kbdv && kbdv->mousevec) { buttons = 0; mouse_packet(0, 0); }
}

/* ------------------------------------------------------------- memory */
void *sys_alloc(uint32_t size)
{
  long p = (long)Malloc((long)size);
  return p > 0 ? (void *)p : NULL;
}

void sys_free(void *p) { if (p) Mfree(p); }
