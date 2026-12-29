/*
 * XNETFTP - VNC server (RFB protocol 3.3 / 3.7 / 3.8, RFC 6143): see and
 * use the Atari desktop from a PC.
 *
 * Copyright (c) 2026 Haltero / Abstract.  MIT licence, see LICENSE.
 */
#ifndef XNETFTP_RFB_H
#define XNETFTP_RFB_H

#include "net.h"

#define RFB_PORT 5900

struct rfb_status {
  int      client;           /* 1: a viewer is connected             */
  ip4_t    ip;               /* its address                          */
  uint32_t updates;          /* screen updates sent                  */
  uint32_t bytes;            /* bytes sent                           */
};

int  rfb_start(uint16_t port);   /* 0 = ok */
void rfb_stop(void);
int  rfb_reboot_due(void);       /* 1 once, after Ctrl+Alt+Del in the viewer */
int  rfb_poll(void);             /* call often; 1: an update is being sent (the
                                    next acknowledgements let it go on) */
void rfb_status(struct rfb_status *st);

/* ---- provided by the platform ---------------------------------------- */
/* The screen as it is in memory.  planes 1, 2, 4 or 8: interleaved bit
 * planes, one 16-bit word per plane for 16 pixels (Atari ST/TT/Falcon);
 * planes 16: one big-endian RGB565 word per pixel (Falcon true colour). */
struct rfb_fb {
  const uint8_t *base;
  int      w, h, planes;
  unsigned bpl;              /* bytes per line                       */
};
int  sys_fb(struct rfb_fb *fb);            /* 0 = ok                     */
int  sys_palette(uint32_t *rgb);           /* 0xRRGGBB, returns the count */
void sys_pointer(int x, int y, int mask);  /* RFB buttons: 1 left, 2 middle, 4 right */
void sys_key(uint32_t keysym, int down);   /* X11 keysym                 */
void sys_input_release(void);              /* let go of keys and buttons */
int  sys_key_room(void);                   /* 1 = the last key was read  */
void *sys_alloc(uint32_t size);            /* NULL if no memory          */
void sys_free(void *p);

#endif
