/*
 * XNETFTP - desk accessory (XNETFTP.ACC): FTP server for the NetUSBee
 * running in the background of the GEM desktop.
 *
 * Copyright (c) 2026 Haltero / Abstract.  MIT licence, see LICENSE.
 *
 * The network is served on AES timer events: it works while the desktop
 * or a GEM program waits for events, and sleeps while a game or a TOS
 * program owns the machine.  All memory is static.
 */
#include <stdio.h>
#include <string.h>
#include <stdarg.h>
#include <osbind.h>
#include <mint/basepage.h>
#include "accgem.h"
#include "config.h"
#include "nic_ne.h"
#include "../src/net.h"
#include "../src/tcp.h"
#include "../src/ftpd.h"

#define WIN_KIND  (NAME|CLOSER|MOVER)
#define COLS 36
#define ROWS 7
#define BTN_ROW 6

#define TICK_IDLE   20       /* ms between two looks at the card        */
#define SLICE_MS    40       /* longest time given to the network       */
#define LINGER_MS   10       /* wait that long for the next frame       */

long _stksize = 16384;

enum { ERR_NONE, ERR_CARD, ERR_MINT, ERR_STIK };

/* ---- English / French (Atari characters in octal) ------------------ */
enum {
  S_TITLE, S_NET, S_ON, S_OFF, S_IP_NONE, S_IP_WAIT, S_IP, S_STATIC, S_LOGIN,
  S_FREE, S_ACCOUNT, S_CLIENTS, S_ERR_CARD, S_ERR_MINT, S_ERR_STIK,
  S_BTN_ON, S_BTN_OFF, S_BTN_MODE, S_NOWIN, S_LIC_TITLE, S_SAVE, S_COUNT
};
static const char *const str_en[S_COUNT] = {
  "  XNETFTP (network) ", "Network: %s", "ON", "OFF", "IP     : -",
  "IP     : waiting for DHCP...", "IP     : %u.%u.%u.%u (%s)", "static",
  "FTP    : port %u, %s", "free access", "account ", "Clients: %d",
  "Error: NetUSBee not found", "Error: not under MiNT", "Error: STiK/STinG is loaded",
  "  Activate  ", " Deactivate ", "[DHCP/Static]",
  "[3][XNETFTP:|no window available][ OK ]", " XNETFTP - Help / About / Licences ",
  "[1][XNETFTP:|cannot write XNETFTP.INF][ OK ]"
};
static const char *const str_fr[S_COUNT] = {
  "  XNETFTP (r\202seau) ", "R\202seau : %s", "ACTIF", "INACTIF", "IP     : -",
  "IP     : attente DHCP...", "IP     : %u.%u.%u.%u (%s)", "fixe",
  "FTP    : port %u, %s", "acc\212s libre", "compte ", "Clients: %d",
  "Erreur: NetUSBee absente", "Erreur: pas sous MiNT", "Erreur: STiK/STinG charg\202",
  "  Activer   ", " D\202sactiver ", "[DHCP/Fixe]",
  "[3][XNETFTP:|plus de fen\210tre disponible][ OK ]", " XNETFTP - Aide / \266 propos / Licences ",
  "[1][XNETFTP:|\202criture de XNETFTP.INF|impossible][ OK ]"
};
static const char *const *tr = str_en;
static int french;
#define T(id) (tr[id])

/* ---- help and licences are part of the program --------------------- */
#include "help_en.h"
#include "help_fr.h"
#include "license_text.h"
static const char *const *help = help_en;
static int help_lines = HELP_EN_LINES;
#define LIC_TOTAL (help_lines + LICENSE_TEXT_LINES)
static const char *lic_line(int i)
{
  return i < help_lines ? help[i] : license_text[i - help_lines];
}

/* ---- state --------------------------------------------------------- */
extern volatile short crit_active;        /* crit.s: a disk alert is shown */
extern long crit_install(void);

static short ap_id, menu_id = -1;
static short vh = -1, phys_h;
static short char_w = 8, char_h = 16;
static short win = -1, wx = -1, wy = -1;
static struct settings cfg;
static char inf_path[] = "C:\\XNETFTP.INF";
static int active, last_err;
static long cpu_type;
static struct ftpd_status fs_now;
static uint32_t rate, rate_bytes, rate_ms; /* KB/s of the running transfer */
static char rows[ROWS][COLS + 24], shown[ROWS][COLS + 24];

uint32_t sys_ms(void) { return *(volatile uint32_t *)0x4ba * 5; }   /* _hz_200 */
void sys_log(const char *fmt, ...) { (void)fmt; }

/* ---- supervisor side ------------------------------------------------ */
static int cookie(long id, long *val)
{
  long *jar = *(long **)0x5a0;
  if (jar) for (; jar[0]; jar += 2) if (jar[0] == id) { if (val) *val = jar[1]; return 1; }
  return 0;
}

static long read_system(void)
{
  long v;
  int lang = -1;
  unsigned char *os = *(unsigned char **)(*(unsigned char **)0x4f2 + 8);
  inf_path[0] = (char)('A' + *(volatile short *)0x446);     /* boot drive */
  if (cookie(0x5f435055L, &v)) cpu_type = v;                /* _CPU */
  if (cookie(0x5f414b50L, &v)) lang = (int)((v >> 8) & 255); /* _AKP */
  if (lang < 0) lang = *(unsigned short *)(os + 0x1c) >> 1;
  french = (lang == 2 || lang == 7);
  return crit_install();
}

/* Make GEMDOS believe the accessory is the running process, so that the
 * files we open and the DTA are ours and not the foreground program's
 * (TOS would close them when that program ends). */
static BASEPAGE **run_ptr(void)
{
  unsigned char *os = *(unsigned char **)(*(unsigned char **)0x4f2 + 8);
  if (*(unsigned short *)(os + 2) >= 0x0102) return *(BASEPAGE ***)(os + 0x28);
  return (BASEPAGE **)((*(unsigned short *)(os + 0x1c) >> 1) == 4 ? 0x873c : 0x602c);
}

/* run fn in supervisor mode, on our own stack, as our own process */
static long run_super(long (*fn)(void))
{
  long r, ssp;
  BASEPAGE **run, *old;
  if (crit_active) return 0;              /* GEMDOS is busy: stay out */
  ssp = Super(0L);
  run = run_ptr();
  old = *run;
  *run = _base;
  r = fn();
  *run = old;
  SuperToUser((void *)ssp);
  return r;
}

static long net_start(void)
{
  struct net_config nc = cfg.net;
  if (cookie(0x4d694e54L, NULL)) return ERR_MINT;
  if (cookie(0x5354694bL, NULL)) return ERR_STIK;
  if (!cfg.have_mac) memset(nc.mac, 0, 6);
  if (nic_open(nc.mac, cpu_type)) return ERR_CARD;
  net_init(&nc);
  ftpd_start(&cfg.ftp);
  active = 1;
  return ERR_NONE;
}

static long net_stop(void)
{
  if (active) { ftpd_stop(); dhcp_stop(); nic_close(); }
  active = 0;
  return 0;
}

/* one slice of network work; returns 1 while data is moving */
static long net_step(void)
{
  uint32_t t0 = sys_ms(), last = t0, now;
  uint32_t seen = net.rx_frames, start = seen;
  int moving = fs_now.busy;                /* wait for the next frame */
  do {
    net_poll();
    net_timers();
    ftpd_poll();
    now = sys_ms();
    if (net.rx_frames != seen) { seen = net.rx_frames; last = now; moving = 1; }
  } while (now - t0 < SLICE_MS && moving && now - last < LINGER_MS);
  ftpd_status(&fs_now);
  moving = fs_now.busy && net.rx_frames != start;
  if (!fs_now.busy) rate_ms = 0;
  else if (!rate_ms) { rate_ms = now; rate_bytes = fs_now.bytes; rate = 0; }
  else if (now - rate_ms >= 1000) {
    rate = fs_now.bytes >= rate_bytes ? (fs_now.bytes - rate_bytes) / 1024 * 1000 / (now - rate_ms) : 0;
    rate_ms = now; rate_bytes = fs_now.bytes;
  }
  return moving;
}

/* ---- status window -------------------------------------------------- */
static void build_rows(void)
{
  int i;
  char acc[40];
  for (i = 0; i < ROWS; i++) memset(rows[i], 0, sizeof(rows[i]));
  sprintf(rows[0], T(S_NET), active ? T(S_ON) : T(S_OFF));
  if (!active) {
    strcpy(rows[1], T(S_IP_NONE));
    if (last_err == ERR_CARD) strcpy(rows[3], T(S_ERR_CARD));
    if (last_err == ERR_MINT) strcpy(rows[3], T(S_ERR_MINT));
    if (last_err == ERR_STIK) strcpy(rows[3], T(S_ERR_STIK));
  } else {
    if (!net.up) strcpy(rows[1], T(S_IP_WAIT));
    else sprintf(rows[1], T(S_IP), (unsigned)(net.ip >> 24), (unsigned)(net.ip >> 16) & 255,
                 (unsigned)(net.ip >> 8) & 255, (unsigned)net.ip & 255,
                 net.cfg.dhcp ? "DHCP" : T(S_STATIC));
    sprintf(rows[3], T(S_CLIENTS), fs_now.sessions);
    strncpy(rows[4], fs_now.what, COLS);
    if (fs_now.what[0]) {
      sprintf(rows[5], "%lu KB", (unsigned long)((fs_now.bytes + 1023) / 1024));
      if (fs_now.busy) sprintf(rows[5] + strlen(rows[5]), "  %lu KB/s", (unsigned long)rate);
    }
  }
  if (cfg.ftp.user[0]) sprintf(acc, "%s%s", T(S_ACCOUNT), cfg.ftp.user);
  else strcpy(acc, T(S_FREE));
  sprintf(rows[2], T(S_LOGIN), (unsigned)cfg.ftp.port, acc);
  rows[2][COLS] = 0;
  sprintf(rows[BTN_ROW], "[%s] %s [?]", active ? T(S_BTN_OFF) : T(S_BTN_ON), T(S_BTN_MODE));
}

#define BTN1_C0 0
#define BTN1_C1 13
#define BTN2_C0 15
#define BTN2_C1 ((int)(BTN2_C0 + strlen(T(S_BTN_MODE)) - 1))
#define BTN3_C0 (BTN2_C1 + 2)
#define BTN3_C1 (BTN3_C0 + 2)

static void button_box(short x, short by, int c0, int c1)
{
  v_box(vh, x + c0 * char_w - 1, by - 1, x + (c1 + 1) * char_w, by + char_h);
}

static int first_row, last_row = ROWS - 1;      /* rows to draw */

static void draw_status(const short *wk, const short *clip)
{
  short r[4], x = wk[0] + char_w / 2;
  int row;
  vs_clip(vh, 1, clip);
  vsf_interior(vh, 1); vsf_color(vh, 0); vsf_perimeter(vh, 0);
  r[0] = wk[0]; r[2] = wk[0] + wk[2] - 1;
  r[1] = first_row ? wk[1] + 2 + first_row * char_h : wk[1];
  r[3] = last_row < ROWS - 1 ? wk[1] + 2 + (last_row + 1) * char_h - 1 : wk[1] + wk[3] - 1;
  if (last_row == BTN_ROW - 1) r[3]--;      /* keep the top line of the buttons */
  vr_recfl(vh, r);
  vswr_mode(vh, 2); vst_color(vh, 1); vst_alignment(vh, 0, 5);
  for (row = first_row; row <= last_row; row++)
    if (rows[row][0]) v_gtext(vh, x, wk[1] + 2 + row * char_h, rows[row]);
  if (last_row == BTN_ROW) {
    short by = wk[1] + 2 + BTN_ROW * char_h;
    button_box(x, by, BTN1_C0, BTN1_C1);
    button_box(x, by, BTN2_C0, BTN2_C1);
    button_box(x, by, BTN3_C0, BTN3_C1);
  }
  vs_clip(vh, 0, clip);
}

static int intersect(const short *a, short *b) /* b = a inter b, x,y,w,h */
{
  short x1 = a[0] > b[0] ? a[0] : b[0];
  short y1 = a[1] > b[1] ? a[1] : b[1];
  short x2 = (a[0] + a[2] < b[0] + b[2]) ? a[0] + a[2] : b[0] + b[2];
  short y2 = (a[1] + a[3] < b[1] + b[3]) ? a[1] + a[3] : b[1] + b[3];
  b[0] = x1; b[1] = y1; b[2] = x2 - x1; b[3] = y2 - y1;
  return b[2] > 0 && b[3] > 0;
}

/* draw the visible parts of a window inside an area */
static void redraw_win(short w, const short *area, void (*draw)(const short *, const short *))
{
  short wk[4], rr[4], clip[4];
  if (w < 0) return;
  wind_get(w, WF_WORKXYWH, &wk[0], &wk[1], &wk[2], &wk[3]);
  wind_update(BEG_UPDATE);
  graf_mouse(256);
  wind_get(w, WF_FIRSTXYWH, &rr[0], &rr[1], &rr[2], &rr[3]);
  while (rr[2] && rr[3]) {
    if (intersect(area ? area : wk, rr)) {
      clip[0] = rr[0]; clip[1] = rr[1];
      clip[2] = rr[0] + rr[2] - 1; clip[3] = rr[1] + rr[3] - 1;
      draw(wk, clip);
    }
    wind_get(w, WF_NEXTXYWH, &rr[0], &rr[1], &rr[2], &rr[3]);
  }
  graf_mouse(257);
  wind_update(END_UPDATE);
}

/* redraw only the lines that changed */
static void refresh(void)
{
  int i, a = -1, b = -1;
  build_rows();
  for (i = 0; i < ROWS; i++)
    if (strcmp(rows[i], shown[i])) { if (a < 0) a = i; b = i; }
  if (a < 0) return;
  memcpy(shown, rows, sizeof(shown));
  first_row = a; last_row = b;
  redraw_win(win, NULL, draw_status);
  first_row = 0; last_row = ROWS - 1;
}

static int ensure_vdi(void);
static void release_vdi(void);

static void open_window(void)
{
  short x, y, w, h, dx, dy, dw, dh;
  if (win >= 0) { wind_set(win, WF_TOP, 0, 0, 0, 0); return; }
  if (!ensure_vdi()) return;
  wind_calc(WC_BORDER, WIN_KIND, 0, 0, (COLS + 1) * char_w, ROWS * char_h + 6, &dx, &dy, &w, &h);
  wind_get(0, WF_WORKXYWH, &dx, &dy, &dw, &dh);
  if (wx < 0) { x = dx + dw - w - 8; y = dy + 8; if (x < dx) x = dx; }
  else { x = wx; y = wy; }
  win = wind_create(WIN_KIND, x, y, w, h);
  if (win < 0) { win = -1; form_alert(1, T(S_NOWIN)); release_vdi(); return; }
  wind_set_str(win, WF_NAME, " XNETFTP ");
  build_rows();
  memcpy(shown, rows, sizeof(shown));
  wind_open(win, x, y, w, h);
}

static void close_window(int gone)
{
  short w, h;
  if (win < 0) return;
  if (!gone) {
    wind_get(win, WF_CURRXYWH, &wx, &wy, &w, &h);
    wind_close(win);
    wind_delete(win);
  }
  win = -1;
  release_vdi();
}

/* ------------------------------------------------------------------ */
/* About / licences window: scrollable view of the embedded texts     */
#define LIC_KIND (NAME|CLOSER|FULLER|MOVER|SIZER|UPARROW|DNARROW|VSLIDE)
static short lic_win = -1;
static int lic_top = 0;
static short lic_full = 0, lic_px, lic_py, lic_pw, lic_ph;

static int lic_visible(void)
{
  short x, y, w, h;
  wind_get(lic_win, WF_WORKXYWH, &x, &y, &w, &h);
  return h / char_h > 0 ? h / char_h : 1;
}

static void lic_clamp(void)
{
  int maxtop = LIC_TOTAL - lic_visible();
  if (maxtop < 0) maxtop = 0;
  if (lic_top > maxtop) lic_top = maxtop;
  if (lic_top < 0) lic_top = 0;
}

static void lic_slider(void)
{
  int vis = lic_visible(), maxtop = LIC_TOTAL - vis;
  long size = (1000L * vis) / LIC_TOTAL;
  if (size > 1000) size = 1000;
  wind_set(lic_win, WF_VSLSIZE, (short)size, 0, 0, 0);
  wind_set(lic_win, WF_VSLIDE, maxtop > 0 ? (short)((1000L * lic_top) / maxtop) : 0, 0, 0, 0);
}

static void lic_draw(const short *wk, const short *clip)
{
  short r[4];
  int row, nrows = wk[3] / char_h + 1;
  vs_clip(vh, 1, clip);
  vsf_interior(vh, 1); vsf_color(vh, 0); vsf_perimeter(vh, 0);
  r[0] = wk[0]; r[1] = wk[1]; r[2] = wk[0] + wk[2] - 1; r[3] = wk[1] + wk[3] - 1;
  vr_recfl(vh, r);
  vswr_mode(vh, 2); vst_color(vh, 1); vst_alignment(vh, 0, 5);
  for (row = 0; row < nrows && lic_top + row < LIC_TOTAL; row++) {
    const char *l = lic_line(lic_top + row);
    if (l[0]) v_gtext(vh, wk[0] + char_w / 2, wk[1] + row * char_h, l);
  }
  vs_clip(vh, 0, clip);
}

static void lic_redraw_all(void) { redraw_win(lic_win, NULL, lic_draw); }

static void lic_scroll_to(int top)
{
  int old = lic_top;
  lic_top = top;
  lic_clamp();
  if (lic_top != old) { lic_slider(); lic_redraw_all(); }
}

static int ensure_vdi(void)
{
  if (vh < 0) {
    vh = v_opnvwk(phys_h);
    if (vh <= 0) { vh = -1; return 0; }
  }
  return 1;
}

static void release_vdi(void)
{
  if (win < 0 && lic_win < 0 && vh > 0) { v_clsvwk(vh); vh = -1; }
}

static void open_lic_window(void)
{
  short dx, dy, dw, dh, x, y, w, h, d;
  if (lic_win >= 0) { wind_set(lic_win, WF_TOP, 0, 0, 0, 0); return; }
  if (!ensure_vdi()) return;
  wind_get(0, WF_WORKXYWH, &dx, &dy, &dw, &dh);
  wind_calc(WC_BORDER, LIC_KIND, 0, 0, (LIC_COLS + 2) * char_w, 20 * char_h, &d, &d, &w, &h);
  if (w > dw) w = dw;
  if (h > dh) h = dh;
  x = dx + (dw - w) / 2; y = dy + (dh - h) / 2;
  lic_win = wind_create(LIC_KIND, dx, dy, dw, dh);
  if (lic_win < 0) { lic_win = -1; form_alert(1, T(S_NOWIN)); release_vdi(); return; }
  lic_top = 0; lic_full = 0;
  wind_set_str(lic_win, WF_NAME, T(S_LIC_TITLE));
  wind_open(lic_win, x, y, w, h);
  lic_slider();
}

static void close_lic_window(int delete_only)
{
  if (lic_win < 0) return;
  if (!delete_only) { wind_close(lic_win); wind_delete(lic_win); }
  lic_win = -1;
  release_vdi();
}

static void lic_message(short *buf)
{
  short x, y, w, h;
  switch (buf[0]) {
  case WM_REDRAW: redraw_win(lic_win, buf + 4, lic_draw); break;
  case WM_TOPPED: wind_set(lic_win, WF_TOP, 0, 0, 0, 0); break;
  case WM_CLOSED: close_lic_window(0); break;
  case WM_MOVED:
    wind_set(lic_win, WF_CURRXYWH, buf[4], buf[5], buf[6], buf[7]);
    break;
  case WM_SIZED:
    if (buf[6] < 20 * char_w) buf[6] = 20 * char_w;
    if (buf[7] < 6 * char_h) buf[7] = 6 * char_h;
    wind_set(lic_win, WF_CURRXYWH, buf[4], buf[5], buf[6], buf[7]);
    lic_clamp(); lic_slider(); lic_redraw_all();
    break;
  case WM_FULLED:
    if (!lic_full) {
      wind_get(lic_win, WF_CURRXYWH, &lic_px, &lic_py, &lic_pw, &lic_ph);
      wind_get(0, WF_WORKXYWH, &x, &y, &w, &h);
      wind_set(lic_win, WF_CURRXYWH, x, y, w, h);
    } else {
      wind_set(lic_win, WF_CURRXYWH, lic_px, lic_py, lic_pw, lic_ph);
    }
    lic_full = !lic_full;
    lic_clamp(); lic_slider(); lic_redraw_all();
    break;
  case WM_ARROWED: {
    int vis = lic_visible();
    switch (buf[4]) {
    case 0: lic_scroll_to(lic_top - vis); break;   /* page up   */
    case 1: lic_scroll_to(lic_top + vis); break;   /* page down */
    case 2: lic_scroll_to(lic_top - 1); break;     /* line up   */
    case 3: lic_scroll_to(lic_top + 1); break;     /* line down */
    }
    break;
  }
  case WM_VSLID: {
    int maxtop = LIC_TOTAL - lic_visible();
    if (maxtop < 0) maxtop = 0;
    lic_scroll_to((int)(((long)buf[4] * maxtop + 500) / 1000));
    break;
  }
  }
}

/* ---- actions -------------------------------------------------------- */
static void save(void)
{
  if (config_save(&cfg, inf_path, french)) form_alert(1, T(S_SAVE));
}

static void set_active(int on)
{
  last_err = ERR_NONE;
  memset(&fs_now, 0, sizeof(fs_now));
  run_super(net_stop);
  if (on) last_err = (int)run_super(net_start);
}

static void handle_click(short mx, short my)
{
  short x, y, w, h, b[8], d[6];
  int col, row;
  if (win < 0 || crit_active) return;
  wind_get(win, WF_WORKXYWH, &x, &y, &w, &h);
  if (mx < x || my < y || mx >= x + w || my >= y + h) return;
  col = (mx - x - char_w / 2) / char_w;
  row = (my - y - 2) / char_h;
  if (row != BTN_ROW) return;
  /* act once, when the button is released */
  evnt_multi(MU_BUTTON, 1, 1, 0, 0, b, &d[0], &d[1], &d[2], &d[3], &d[4], &d[5]);
  if (col >= BTN1_C0 && col <= BTN1_C1) {
    set_active(!active);
    cfg.on = active;
    save();
  } else if (col >= BTN2_C0 && col <= BTN2_C1) {
    cfg.net.dhcp = !cfg.net.dhcp;
    if (active) set_active(1);
    save();
  } else if (col >= BTN3_C0 && col <= BTN3_C1)
    open_lic_window();
  refresh();
}

static void message(short *buf)
{
  if (buf[0] == AC_OPEN) {
    if (buf[4] == menu_id) open_window();
  } else if (buf[0] == AC_CLOSE) {          /* the AES removed our windows */
    if (buf[3] == menu_id) { close_window(1); close_lic_window(1); }
  } else if (lic_win >= 0 && buf[3] == lic_win) {
    lic_message(buf);
  } else if (win >= 0 && buf[3] == win) {
    switch (buf[0]) {
    case WM_REDRAW: redraw_win(win, buf + 4, draw_status); break;
    case WM_TOPPED: wind_set(win, WF_TOP, 0, 0, 0, 0); break;
    case WM_CLOSED: close_window(0); break;
    case WM_MOVED:
      wind_set(win, WF_CURRXYWH, buf[4], buf[5], buf[6], buf[7]);
      wx = buf[4]; wy = buf[5];
      break;
    }
  }
}

int main(void)
{
  short buf[8], mx, my, mb, ks, kr, nc, ev, d1, d2, d3, top;
  int down = 0;
  long moving = 0;

  Supexec(read_system);
  ap_id = appl_init();
  phys_h = graf_handle(&char_w, &char_h, &d1, &d2);
  if (french) { tr = str_fr; help = help_fr; help_lines = HELP_FR_LINES; }
  menu_id = menu_register(ap_id, T(S_TITLE));

  if (config_load(&cfg, inf_path)) config_save(&cfg, inf_path, french);
  if (cfg.on) set_active(1);

  for (;;) {
    short flags = MU_MESAG;
    top = -1;
    if (active) flags |= MU_TIMER;
    if (win >= 0) {
      wind_get(0, WF_TOP, &top, &d1, &d2, &d3);
      if (top == win) flags |= MU_BUTTON;
    }
    ev = evnt_multi(flags, 1, 1, 1, moving ? 0 : TICK_IDLE, buf, &mx, &my, &mb, &ks, &kr, &nc);
    if (ev & MU_MESAG) message(buf);
    if (ev & MU_BUTTON) {
      if (wind_find(mx, my) == win) handle_click(mx, my);
      down = 1;
    } else if ((ev & MU_TIMER) && win >= 0 && top == win) {
      /* a short click can fall between two timer events */
      graf_mkstate(&mx, &my, &mb, &ks);
      if ((mb & 1) && !down && wind_find(mx, my) == win) handle_click(mx, my);
      down = mb & 1;
    }
    if (active) moving = run_super(net_step); else moving = 0;
    refresh();
  }
  return 0;
}
