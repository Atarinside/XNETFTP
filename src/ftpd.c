/*
 * XNETFTP - FTP server.
 *
 * Copyright (c) 2026 Haltero / Abstract.  MIT licence, see LICENSE.
 *
 * Written from RFC 959 (FTP), RFC 2428 (EPSV), RFC 3659 (SIZE, MDTM,
 * REST, MLST/MLSD).  Passive mode only (PASV / EPSV), which is what
 * FileZilla uses by default.
 *
 * The client sees a Unix-like tree: "/" holds one folder per drive,
 * "/C/GAMES/RICK3D.PRG" is C:\GAMES\RICK3D.PRG.
 */
#include <stdio.h>
#include <string.h>
#include <stdarg.h>
#include "net.h"
#include "tcp.h"
#include "fs.h"
#include "ftpd.h"

#define PATH_MAX_V   160
#define LINE_MAX_C   300
#define WBUF_SIZE    8192
#define IDLE_MS      (15UL * 60 * 1000)
#define PASV_FIRST   50000
#define PASV_COUNT   64

enum { X_NONE, X_LIST, X_NLST, X_MLSD, X_RETR, X_STOR };

struct session {
  int      used;
  tcp_conn *ctrl;
  char     line[LINE_MAX_C];
  unsigned llen;
  int      skip_line, iac;
  int      logged, user_ok;
  char     cwd[PATH_MAX_V];
  char     rnfr[PATH_MAX_V];
  char     open_path[PATH_MAX_V]; /* file of the running transfer        */
  uint32_t rest;
  uint32_t sent;            /* STOR of a long name: its key, or 0       */
  struct tcp_listener *pasv;
  tcp_conn *data;
  int      xfer;            /* X_... of the running (or waiting) transfer */
  int      started;         /* the data connection is there              */
  int      eof;             /* everything was given to TCP               */
  long     fh;
  int      root_list;       /* listing "/": the drives                   */
  uint32_t drv_mask;
  int      drv_next;
  struct fs_dir dir;
  int      dir_open;
  struct fs_entry single;   /* LIST of one file                          */
  int      single_left;
  uint8_t  wbuf[WBUF_SIZE];  /* STOR: data to write; RETR: data read      */
  unsigned wlen, rpos;       /* bytes in wbuf; RETR: already sent          */
  unsigned rfirst;           /* RETR: size of the first read               */
  int      werr;
  uint32_t bytes;
  uint32_t last_seen;
  int      quitting;
  char     what[48];
};

static struct session sess[FTP_SESSIONS];
static struct ftpd_config cfg;
static uint32_t reboot_at;      /* 0: no restart asked */
static struct tcp_listener *ctrl_listener;
static uint16_t pasv_next;
static uint32_t files_in, files_out, last_bytes;
static char last_what[48];
static uint32_t total_bytes;               /* all the transfers */

static const char *const months[] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun",
  "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };

/* ------------------------------------------------------------- replies */
static void reply(struct session *s, const char *fmt, ...)
{
  char buf[LINE_MAX_C];
  va_list ap;
  int n;
  if (!s->ctrl) return;
  va_start(ap, fmt);
  n = vsnprintf(buf, sizeof(buf) - 2, fmt, ap);
  va_end(ap);
  if (n < 0) return;
  if (n > (int)sizeof(buf) - 3) n = (int)sizeof(buf) - 3;
  buf[n++] = '\r'; buf[n++] = '\n';
  tcp_write(s->ctrl, buf, (unsigned)n);
}

/* --------------------------------------------------------------- paths */
static int upcase(int c) { return (c >= 'a' && c <= 'z') ? c - 32 : c; }

/* cwd + argument -> normalised absolute virtual path ("/", "/C/DIR") */
static int path_resolve(const char *cwd, const char *arg, char *out)
{
  char tmp[PATH_MAX_V * 2];
  char *p, *comp;
  size_t olen = 0;
  if (!arg || !*arg) arg = ".";
  if (arg[0] && arg[1] == ':') {           /* "C:\DIR" -> "/C/DIR" */
    snprintf(tmp, sizeof(tmp), "/%c/%s", arg[0], arg[2] ? arg + 2 : "");
  } else if (arg[0] == '/' || arg[0] == '\\')
    snprintf(tmp, sizeof(tmp), "%s", arg);
  else
    snprintf(tmp, sizeof(tmp), "%s/%s", cwd, arg);
  for (p = tmp; *p; p++) if (*p == '\\') *p = '/';
  out[0] = 0;
  p = tmp;
  while (*p) {
    while (*p == '/') p++;
    if (!*p) break;
    comp = p;
    while (*p && *p != '/') p++;
    if (*p) *p++ = 0;
    if (!strcmp(comp, ".")) continue;
    if (!strcmp(comp, "..")) {
      while (olen > 0 && out[olen - 1] != '/') olen--;
      if (olen > 0) olen--;
      out[olen] = 0;
      continue;
    }
    if (olen + strlen(comp) + 2 >= PATH_MAX_V) return -1;
    out[olen++] = '/';
    strcpy(out + olen, comp);
    olen += strlen(comp);
  }
  if (olen == 0) strcpy(out, "/");
  /* the drive folder is one letter, keep it upper case */
  if (out[1] && (out[2] == 0 || out[2] == '/')) out[1] = (char)upcase(out[1]);
  return 0;
}

/* virtual -> native.  Returns 1 for "/", 0 for a path, -1 if invalid */
static int to_native(const char *v, char *out)
{
  int d;
  const char *r;
  char *o;
  if (!strcmp(v, "/")) { out[0] = 0; return 1; }
  if (v[0] != '/' || !v[1] || (v[2] && v[2] != '/')) return -1;
  if (strpbrk(v, "*?:")) return -1;        /* no wildcards for GEMDOS */
  d = upcase(v[1]);
  if (d < 'A' || d > 'Z' || !(fs_drives() & (1UL << (d - 'A')))) return -1;
  if (!cfg.floppies && d < 'C') return -1;
  out[0] = (char)d; out[1] = ':'; out[2] = '\\';
  o = out + 3;
  for (r = v[2] ? v + 3 : v + 2; *r && o < out + PATH_MAX_V - 1; r++)
    *o++ = (*r == '/') ? '\\' : *r;
  *o = 0;
  return 0;
}

/* Does it exist?  If so v gets the name that is on the disk: GEMDOS also
 * finds "UNNOMDED" when asked for "UnNomDeDossier". */
static int exists(char *v)
{
  char n[PATH_MAX_V], *b;
  struct fs_entry e;
  int k = to_native(v, n);
  if (k == 1) return 1;
  if (k < 0) return 0;
  if (n[3] == 0) return 1;
  if (fs_stat(n, &e)) return 0;
  b = strrchr(v, '/') + 1;
  /* (with a space, what GEMDOS shows is not the real name) */
  if (*b && e.name[0] && !strchr(b, ' ') && (size_t)(b - v) + strlen(e.name) < PATH_MAX_V)
    strcpy(b, e.name);
  return 1;
}

/* Make a name that GEMDOS can find again: "Fatal Fury.pdf" would be stored
 * as "FATAL FU.PDF" but shown as "FATAL.PDF", which finds nothing.  Spaces
 * and other forbidden characters become '_', accents are dropped, only the
 * last dot stays.  In place, never longer. */
static void safe_name(char *p)
{
  static const char latin[] = "AAAAAAACEEEEIIIIDNOOOOOxOUUUUYTsaaaaaaaceeeeiiiidnooooo_ouuuuyty";
  uint8_t *i = (uint8_t *)p;
  char *o = p, *dot = strrchr(p, '.');
  if (dot && !dot[1]) dot = NULL;
  for (; *i; i++) {
    int c = *i;
    if (c == 0xc3 && i[1] >= 0x80 && i[1] < 0xc0) c = latin[*++i - 0x80];   /* UTF-8 */
    else if (c >= 0x80) { while (i[1] >= 0x80 && i[1] < 0xc0) i++; c = '_'; }
    else if (c <= ' ' || c == 127 || strchr("\"*+,/:;<=>?[\\]|", c)) c = '_';
    else if (c == '.' && ((char *)i != dot || o == p)) c = '_';
    *o++ = (char)c;
  }
  *o = 0;
}

/* ---- long names.  GEMDOS keeps 8 + 3 characters, so two of them can end up
 * as the same one.  What each long name became is remembered, for the
 * client may go on using it. */
struct sent { uint32_t key; char name[31]; char whole; };
static struct sent sent[64];
static int sent_next;

/* the 8 + 3 form of a name */
static void cut_name(const char *a, char *base, char *ext)
{
  char t[PATH_MAX_V], *dot;
  int i;
  strcpy(t, a);
  safe_name(t);
  dot = strchr(t, '.');
  if (dot) *dot++ = 0;
  for (i = 0; i < 8 && t[i]; i++) base[i] = (char)upcase(t[i]);
  base[i] = 0;
  for (i = 0; dot && i < 3 && dot[i]; i++) ext[i] = (char)upcase(dot[i]);
  ext[i] = 0;
}

/* Is this name stored under another one?  Then "out" gets the 8 + 3 form. */
static int is_long(const char *a, char *out)
{
  char b[9], x[4];
  cut_name(a, b, x);
  sprintf(out, "%s%s%s", b, x[0] ? "." : "", x);
  while (*out && *out == upcase(*a)) { out++; a++; }
  return *out || *a;
}

static uint32_t sent_key(const char *folder, const char *name)
{
  uint32_t h = 2166136261UL;
  for (; *folder; folder++) h = (h ^ (uint8_t)upcase(*folder)) * 16777619UL;
  h = (h ^ '/') * 16777619UL;
  for (; *name; name++) h = (h ^ (uint8_t)upcase(*name)) * 16777619UL;
  return h ? h : 1;
}

static struct sent *sent_find(uint32_t key)
{
  int i;
  for (i = 0; i < 64; i++) if (key && sent[i].key == key) return &sent[i];
  return NULL;
}

/* The highest x of the NAME~x in this folder, 0 if there is only NAME, -1 if
 * there is none. */
static int last_number(const char *folder, const char *b, const char *x)
{
  static struct fs_dir d;
  static struct fs_entry e;
  char n[PATH_MAX_V];
  int max = -1;
  if (to_native(folder, n) != 0 || fs_dir_open(&d, n)) return -1;
  while (fs_dir_next(&d, &e)) {
    char *dot = strrchr(e.name, '.'), *t, *q;
    int k = 0, i;
    if (dot) *dot++ = 0;
    for (q = e.name; *q; q++) *q = (char)upcase(*q);
    for (q = dot; q && *q; q++) *q = (char)upcase(*q);
    if (strcmp(dot ? dot : "", x)) continue;
    if (!strcmp(e.name, b)) { if (max < 0) max = 0; continue; }
    t = strrchr(e.name, '~');
    if (!t || !t[1]) continue;
    for (q = t + 1; *q >= '0' && *q <= '9' && q < t + 5; q++) k = k * 10 + *q - '0';
    if (*q) continue;
    i = 7 - (int)(q - t - 1);              /* room for the letters */
    if ((int)strlen(b) < i) i = (int)strlen(b);
    if ((int)(t - e.name) == i && !strncmp(e.name, b, (size_t)i) && k > max) max = k;
  }
  fs_dir_close(&d);
  return max;
}

/* v names something that should exist.  If it does not, try the name it got
 * when it was sent here, then the real name behind what GEMDOS shows.
 * Returns -1 if it could be one of several files. */
static int locate(char *v)
{
  char t[PATH_MAX_V], last[PATH_MAX_V], shortn[13], *b;
  struct sent *e;
  int k, plain;
  if (!v[1] || v[2] != '/') return 0;
  b = strrchr(v, '/');
  strcpy(last, b + 1);
  /* the folder first */
  if (b > v + 2) {
    *b = 0;
    k = exists(v) ? 0 : locate(v);
    if (k || strlen(v) + strlen(last) + 2 > PATH_MAX_V) { strcat(v, "/"); return k; }
    strcat(v, "/"); strcat(v, last);
    b = strrchr(v, '/');
  }
  plain = !is_long(last, shortn);
  if (!plain) {
    *b = 0;
    e = sent_find(sent_key(v, last));
    *b = '/';
    if (e) {
      if ((b - v) + 34 < PATH_MAX_V) strcpy(b + 1, e->name);
      if (exists(v)) return 0;
      strcpy(b + 1, last);
    }
    /* a name with a space may really be on the disk, "FATAL FU.PDF" */
    if (strlen(last) <= 12 && exists(v)) return 0;
    if (cfg.number) {
      char bs[9], x[4];
      cut_name(last, bs, x);
      *b = 0; k = last_number(v, bs, x); *b = '/';
      if (k > 0) return -1;                /* which one? */
    }
  }
  if (exists(v)) return 0;
  strcpy(t, v);
  safe_name(strrchr(t, '/') + 1);
  if (exists(t)) { strcpy(v, t); return 0; }
  if (to_native(v, t) != 0) return 0;
  k = fs_real_name(t, (int)sizeof(t));
  if (k == 1) strcpy(strrchr(v, '/') + 1, strrchr(t, '\\') + 1);
  return k < 0 ? -1 : 0;
}

/* The name for a file being sent, from what new_name() made of it.
 * Returns -1 if there is no number left. */
static int file_name(struct session *s, char *v, const char *asked, int resume)
{
  char *b = strrchr(v, '/'), shortn[13], bs[9], x[4], num[8];
  struct sent *e;
  int k;
  s->sent = 0;
  if (!b || b < v + 2 || (b - v) + 34 > PATH_MAX_V || !is_long(asked, shortn)) return 0;
  *b = 0;
  s->sent = sent_key(v, asked);
  e = sent_find(s->sent);
  k = -1;
  if (cfg.number) {
    if (e && (resume || !e->whole)) {      /* the same one, again */
      snprintf(shortn, sizeof(shortn), "%s", e->name);
    } else if (!resume) {
      cut_name(asked, bs, x);
      k = last_number(v, bs, x);
      if (k >= 999) { *b = '/'; return -1; }
      if (k >= 0) {
        k = sprintf(num, "~%d", k + 1);
        bs[8 - k] = 0;
        sprintf(shortn, "%s%s%s%s", bs, num, x[0] ? "." : "", x);
      }
    }
    strcpy(b + 1, shortn);
  }
  *b = '/';
  return 0;
}

/* the file was created: remember the name it got */
static void file_named(struct session *s, const char *v)
{
  struct sent *e = sent_find(s->sent);
  if (!s->sent) return;
  if (!e) { e = &sent[sent_next]; sent_next = (sent_next + 1) % 64; }
  e->key = s->sent;
  e->whole = 0;
  snprintf(e->name, sizeof(e->name), "%s", strrchr(v, '/') + 1);
}

/* it is complete */
static void stored(struct session *s)
{
  struct sent *e = sent_find(s->sent);
  files_in++;
  if (e) {
    e->whole = 1;
    reply(s, "226 Stored as %s (%lu bytes).", e->name, (unsigned long)s->bytes);
  } else reply(s, "226 Transfer complete (%lu bytes).", (unsigned long)s->bytes);
}

/* v names something new */
static void new_name(char *v)
{
  char *b = strrchr(v, '/'), last[PATH_MAX_V];
  if (!b || b < v + 2) return;
  strcpy(last, b + 1);
  safe_name(last);
  *b = 0;
  locate(v);
  if (strlen(v) + strlen(last) + 2 > PATH_MAX_V) last[0] = 0;
  strcat(v, "/");
  strcat(v, last);
}

/* is this virtual path an existing folder? */
static int is_dir(const char *v)
{
  char n[PATH_MAX_V];
  struct fs_entry e;
  int k = to_native(v, n);
  if (k == 1) return 1;
  if (k < 0) return 0;
  if (n[3] == 0) return 1;                 /* drive root */
  return fs_stat(n, &e) == 0 && e.isdir;
}

/* ------------------------------------------------------ data transfers */
static void data_recv(tcp_conn *c, const uint8_t *d, unsigned len);
static void data_sent(tcp_conn *c);
static void data_peer_closed(tcp_conn *c);
static void data_closed(tcp_conn *c, int err);
static const struct tcp_cb data_cb = { data_recv, data_sent, data_peer_closed, data_closed };

static void end_listing(struct session *s)
{
  if (s->dir_open) { fs_dir_close(&s->dir); s->dir_open = 0; }
}

/* stop the transfer and drop the data connection */
static void stored(struct session *s);

static void xfer_reset(struct session *s)
{
  end_listing(s);
  if (s->fh >= 0) { fs_close(s->fh); s->fh = -1; }
  if (s->data) { s->data->cb = NULL; s->data->app = NULL; s->data = NULL; }
  if (s->pasv) { tcp_unlisten(s->pasv); s->pasv = NULL; }
  if (s->xfer != X_NONE) last_bytes = s->bytes;
  s->xfer = X_NONE; s->started = 0; s->eof = 0; s->wlen = 0; s->werr = 0;
  s->what[0] = 0;
}

static void xfer_done(struct session *s, int ok)
{
  if (s->xfer == X_RETR && ok) files_out++;
  if (s->xfer == X_STOR && ok) stored(s);
  else if (ok) reply(s, "226 Transfer complete (%lu bytes).", (unsigned long)s->bytes);
  xfer_reset(s);
}

static void dos_date(char *out, size_t n, const struct fs_entry *e, int mlsd)
{
  if (mlsd)
    snprintf(out, n, "%04d%02d%02d%02d%02d%02d", e->year, e->mon, e->day, e->hour, e->min, e->sec);
  else
    snprintf(out, n, "%s %2d  %04d", months[(e->mon >= 1 && e->mon <= 12) ? e->mon - 1 : 0],
             e->day, e->year);
}

/* one listing line for an entry */
static int list_line(struct session *s, const struct fs_entry *e, char *out, size_t n)
{
  char date[24];
  if (s->xfer == X_NLST)
    return snprintf(out, n, "%s\r\n", e->name);
  if (s->xfer == X_MLSD) {
    dos_date(date, sizeof(date), e, 1);
    if (e->isdir) return snprintf(out, n, "type=dir;modify=%s; %s\r\n", date, e->name);
    return snprintf(out, n, "type=file;size=%lu;modify=%s; %s\r\n",
                    (unsigned long)e->size, date, e->name);
  }
  dos_date(date, sizeof(date), e, 0);
  return snprintf(out, n, "%s 1 atari atari %10lu %s %s\r\n",
                  e->isdir ? "drwxr-xr-x" : e->readonly ? "-r--r--r--" : "-rw-r--r--", (unsigned long)e->size, date, e->name);
}

/* next entry of the running listing; 0 at the end */
static int list_next(struct session *s, struct fs_entry *e)
{
  if (s->root_list == 1) {
    while (s->drv_next < 26) {
      int d = s->drv_next++;
      if (!(s->drv_mask & (1UL << d))) continue;
      if (!cfg.floppies && d < 2) continue;
      memset(e, 0, sizeof(*e));
      e->name[0] = (char)('A' + d);
      e->isdir = 1; e->year = 2026; e->mon = 1; e->day = 1;
      return 1;
    }
    return 0;
  }
  if (s->root_list < 0) {                  /* LIST of a single file */
    if (!s->single_left) return 0;
    s->single_left = 0;
    *e = s->single;
    return 1;
  }
  while (s->dir_open && fs_dir_next(&s->dir, e)) {
    if (!strcmp(e->name, ".") || !strcmp(e->name, "..")) continue;
    return 1;
  }
  return 0;
}

/* give TCP as much data as it takes */
static void pump(struct session *s)
{
  tcp_conn *c = s->data;
  if (!c || !s->started) return;
  if (s->xfer == X_RETR && !s->eof) {
    /* the disk is read in aligned blocks of WBUF_SIZE, and the network
     * gets full segments: both are much faster that way */
    for (;;) {
      unsigned room = tcp_space(c), n;
      if (s->rpos == s->wlen) {
        long r;
        if (room < TCP_MSS) break;
        r = fs_read(s->fh, s->wbuf, (long)(s->rfirst ? s->rfirst : WBUF_SIZE));
        s->rfirst = 0;
        if (r <= 0) {
          fs_close(s->fh); s->fh = -1;
          s->eof = 1;
          if (r < 0) { reply(s, "451 Read error."); tcp_abort(c); s->data = NULL; xfer_reset(s); return; }
          tcp_close(c);
          break;
        }
        s->rpos = 0; s->wlen = (unsigned)r;
      }
      n = s->wlen - s->rpos;
      if (n > room) n = room;
      if (n < TCP_MSS && n < s->wlen - s->rpos) break;  /* wait for a full segment */
      n = tcp_write(c, s->wbuf + s->rpos, n);
      if (!n) break;
      s->rpos += n;
      s->bytes += n;
      total_bytes += n;
    }
  } else if ((s->xfer == X_LIST || s->xfer == X_NLST || s->xfer == X_MLSD) && !s->eof) {
    char line[200];
    struct fs_entry e;
    while (tcp_space(c) >= sizeof(line)) {
      int n;
      if (!list_next(s, &e)) {
        end_listing(s);
        s->eof = 1;
        tcp_close(c);
        break;
      }
      n = list_line(s, &e, line, sizeof(line));
      if (n > 0) { tcp_write(c, line, (unsigned)n); s->bytes += (uint32_t)n; }
    }
  }
  /* finished when the peer acknowledged everything */
  if (s->eof && s->xfer != X_STOR && s->data && tcp_unacked(s->data) == 0)
    xfer_done(s, 1);
}

static void start_xfer(struct session *s)
{
  s->started = 1;
  pump(s);
}

static int data_accept(tcp_conn *c, void *arg)
{
  struct session *s = arg;
  if (!s->used || s->data) return 0;
  s->pasv = NULL;                          /* one-shot: the stack removes it */
  s->data = c;
  c->cb = &data_cb;
  c->app = s;
  if (s->xfer != X_NONE) start_xfer(s);
  return 1;
}

static void stor_flush(struct session *s)
{
  if (s->wlen && s->fh >= 0 && !s->werr) {
    long w = fs_write(s->fh, s->wbuf, (long)s->wlen);
    if (w != (long)s->wlen) s->werr = 1;
  }
  s->wlen = 0;
}

static void data_recv(tcp_conn *c, const uint8_t *d, unsigned len)
{
  struct session *s = c->app;
  if (!s || s->xfer != X_STOR) return;
  s->bytes += len;
  total_bytes += len;
  while (len) {
    unsigned n = WBUF_SIZE - s->wlen;
    if (n > len) n = len;
    memcpy(s->wbuf + s->wlen, d, n);
    s->wlen += n; d += n; len -= n;
    if (s->wlen == WBUF_SIZE) stor_flush(s);
  }
  if (s->werr) {
    reply(s, "452 Write error (disk full?).");
    tcp_abort(c);
    s->data = NULL;
    xfer_reset(s);
  }
}

static void data_sent(tcp_conn *c)
{
  struct session *s = c->app;
  if (s) pump(s);
}

static void data_peer_closed(tcp_conn *c)
{
  struct session *s = c->app;
  if (!s) return;
  if (s->xfer == X_STOR) {               /* upload finished */
    stor_flush(s);
    if (s->fh >= 0) { fs_close(s->fh); s->fh = -1; }
    tcp_close(c);
    if (s->werr) { reply(s, "452 Write error (disk full?)."); xfer_reset(s); }
    else xfer_done(s, 1);
  }
}

static void data_closed(tcp_conn *c, int err)
{
  struct session *s = c->app;
  if (!s || s->data != c) return;
  s->data = NULL;
  if (s->xfer == X_STOR) {
    stor_flush(s);
    if (err) reply(s, "426 Connection closed; transfer aborted.");
    else if (s->werr) reply(s, "452 Write error (disk full?).");
    else stored(s);
    xfer_reset(s);
  } else if (s->xfer != X_NONE) {
    if (s->eof && !err) xfer_done(s, 1);
    else { reply(s, "426 Connection closed; transfer aborted."); xfer_reset(s); }
  }
}

/* ------------------------------------------------------------ commands */
static void cmd_pasv(struct session *s, int extended)
{
  int i;
  if (s->data) { tcp_abort(s->data); s->data = NULL; }
  if (s->pasv) { tcp_unlisten(s->pasv); s->pasv = NULL; }
  for (i = 0; i < PASV_COUNT && !s->pasv; i++) {
    uint16_t port = (uint16_t)(PASV_FIRST + pasv_next);
    pasv_next = (uint16_t)((pasv_next + 1) % PASV_COUNT);
    s->pasv = tcp_listen(port, 1, 1, s->ctrl->rip, data_accept, s);
    if (s->pasv) {
      if (extended)
        reply(s, "229 Entering Extended Passive Mode (|||%u|)", port);
      else
        reply(s, "227 Entering Passive Mode (%u,%u,%u,%u,%u,%u).",
              (unsigned)(net.ip >> 24), (unsigned)(net.ip >> 16) & 255,
              (unsigned)(net.ip >> 8) & 255, (unsigned)net.ip & 255, port >> 8, port & 255);
      return;
    }
  }
  reply(s, "425 Cannot open a passive port.");
}

/* begin LIST / NLST / MLSD / RETR / STOR once checked */
static void begin(struct session *s, int type, const char *what)
{
  if (!s->pasv && !s->data) {
    reply(s, "425 Use PASV or EPSV first.");
    if (s->fh >= 0) { fs_close(s->fh); s->fh = -1; }
    end_listing(s);
    return;
  }
  s->xfer = type;
  s->bytes = 0; s->eof = 0; s->wlen = 0; s->rpos = 0; s->werr = 0;
  snprintf(s->what, sizeof(s->what), "%s", what);
  snprintf(last_what, sizeof(last_what), "%s", what);
  reply(s, "150 Opening data connection.");
  if (s->data) start_xfer(s);
}

static void cmd_list(struct session *s, int type, const char *arg)
{
  char v[PATH_MAX_V], n[PATH_MAX_V];
  int k;
  struct fs_entry e;
  /* LIST -la, LIST -a DIR: ignore the options */
  while (arg && *arg == '-') { while (*arg && *arg != ' ') arg++; while (*arg == ' ') arg++; }
  if (path_resolve(s->cwd, arg && *arg ? arg : ".", v) < 0) { reply(s, "550 Bad path."); return; }
  locate(v);
  k = to_native(v, n);
  s->root_list = 0; s->dir_open = 0;
  if (k == 1) {
    s->root_list = 1; s->drv_mask = fs_drives(); s->drv_next = 0;
  } else if (k < 0) {
    reply(s, "550 No such file or folder."); return;
  } else if (n[3] == 0 || (fs_stat(n, &e) == 0 && e.isdir)) {
    if (fs_dir_open(&s->dir, n) == 0) s->dir_open = 1;
  } else if (fs_stat(n, &e) == 0) {
    /* a file: list just it */
    s->single = e;
    s->single_left = 1;
    s->root_list = -1;
  } else {
    reply(s, "550 No such file or folder."); return;
  }
  begin(s, type, type == X_MLSD ? "MLSD" : "LIST");
}

static int in_use(const char *n);

static void cmd_retr(struct session *s, const char *arg)
{
  char v[PATH_MAX_V], n[PATH_MAX_V], what[48];
  const char *base;
  struct fs_entry e;
  if (path_resolve(s->cwd, arg, v) < 0 || locate(v) || to_native(v, n) != 0 || fs_stat(n, &e) || e.isdir) {
    reply(s, "550 No such file."); s->rest = 0; return;
  }
  s->fh = fs_open_read(n);
  strcpy(s->open_path, n);
  if (s->fh < 0) { reply(s, "550 Cannot open the file."); s->rest = 0; return; }
  if (s->rest) {
    if (s->rest > e.size || fs_seek(s->fh, s->rest)) {
      fs_close(s->fh); s->fh = -1; s->rest = 0;
      reply(s, "554 Bad restart position."); return;
    }
  }
  s->rfirst = WBUF_SIZE - (unsigned)(s->rest % WBUF_SIZE);
  s->rest = 0;
  base = strrchr(v, '/');
  snprintf(what, sizeof(what), "RETR %s", base ? base + 1 : v);
  begin(s, X_RETR, what);
}

static void cmd_stor(struct session *s, const char *arg, int append)
{
  char v[PATH_MAX_V], n[PATH_MAX_V], asked[PATH_MAX_V], what[48];
  const char *base;
  if (path_resolve(s->cwd, arg, v) < 0) v[0] = 0;
  base = strrchr(v, '/');
  strcpy(asked, base ? base + 1 : "");
  if (!v[0] || (new_name(v), file_name(s, v, asked, append || s->rest)) || (exists(v), to_native(v, n)) != 0 || n[3] == 0) {
    reply(s, "553 Bad file name."); s->rest = 0; return;
  }
  if (in_use(n)) { reply(s, "450 This file is being transferred."); s->rest = 0; return; }
  s->fh = fs_open_write(n, append, s->rest);
  if (s->fh >= 0 && exists(v)) { to_native(v, n); file_named(s, v); }  /* the name it really got */
  strcpy(s->open_path, n);
  s->rest = 0;
  if (s->fh < 0) {
    struct fs_entry e;
    if (fs_stat(n, &e) == 0 && e.readonly) reply(s, "553 The file is read-only: delete it first.");
    else reply(s, "553 Cannot create the file.");
    return;
  }
  base = strrchr(v, '/');
  snprintf(what, sizeof(what), "STOR %s", base ? base + 1 : v);
  begin(s, X_STOR, what);
}

static void cmd_mlst(struct session *s, const char *arg)
{
  char v[PATH_MAX_V], n[PATH_MAX_V], date[24];
  struct fs_entry e;
  int k;
  if (path_resolve(s->cwd, arg, v) < 0 || locate(v) || (k = to_native(v, n)) < 0) { reply(s, "550 No such file."); return; }
  memset(&e, 0, sizeof(e));
  if (k == 1 || n[3] == 0) { e.isdir = 1; e.year = 2026; e.mon = 1; e.day = 1; }
  else if (fs_stat(n, &e)) { reply(s, "550 No such file."); return; }
  dos_date(date, sizeof(date), &e, 1);
  reply(s, "250-Listing %s", v);
  if (e.isdir) reply(s, " type=dir;modify=%s; %s", date, v);
  else reply(s, " type=file;size=%lu;modify=%s; %s", (unsigned long)e.size, date, v);
  reply(s, "250 End.");
}

/* being sent or received by one of the sessions? */
static int in_use(const char *n)
{
  int i;
  for (i = 0; i < FTP_SESSIONS; i++) {
    const char *a = sess[i].open_path, *b = n;
    if (!sess[i].used || sess[i].fh < 0) continue;
    while (*a && upcase(*a) == upcase(*b)) { a++; b++; }
    if (!*a && !*b) return 1;
  }
  return 0;
}

static void cmd_file_op(struct session *s, const char *cmd, const char *arg)
{
  char v[PATH_MAX_V], n[PATH_MAX_V];
  struct fs_entry e;
  if (path_resolve(s->cwd, arg, v) < 0) { reply(s, "550 Bad path."); return; }
  if (!strcmp(cmd, "MKD") || !strcmp(cmd, "XMKD") || !strcmp(cmd, "RNTO")) new_name(v);
  else if (locate(v)) { reply(s, "550 This could be one of several files: refresh the list, use the name on the disk."); return; }
  if (to_native(v, n) != 0 || n[3] == 0) { reply(s, "550 Not allowed here."); return; }
  if (!strcmp(cmd, "DELE")) {
    int r;
    if (in_use(n)) { reply(s, "450 This file is being transferred."); return; }
    r = fs_delete(n);
    if (r == 0) reply(s, "250 Deleted.");
    else if (r == -33) reply(s, "550 No such file.");
    else if (r == -13) reply(s, "550 The disk is write protected.");
    else reply(s, "550 Cannot delete (TOS error %d).", r);
  } else if (!strcmp(cmd, "MKD") || !strcmp(cmd, "XMKD")) {
    if (fs_mkdir(n)) reply(s, "550 Cannot create the folder.");
    else { exists(v); reply(s, "257 \"%s\" created.", v); }
  } else if (!strcmp(cmd, "RMD") || !strcmp(cmd, "XRMD")) {
    if (fs_rmdir(n)) reply(s, "550 Cannot remove the folder (not empty?)."); else reply(s, "250 Removed.");
  } else if (!strcmp(cmd, "RNFR")) {
    if (fs_stat(n, &e)) { reply(s, "550 No such file."); return; }
    if (in_use(n)) { reply(s, "450 This file is being transferred."); return; }
    strcpy(s->rnfr, n);
    reply(s, "350 Ready for RNTO.");
  } else if (!strcmp(cmd, "RNTO")) {
    if (!s->rnfr[0]) { reply(s, "503 RNFR first."); return; }
    if (fs_rename(s->rnfr, n)) reply(s, "553 Cannot rename."); else reply(s, "250 Renamed.");
    s->rnfr[0] = 0;
  } else if (!strcmp(cmd, "SIZE")) {
    if (fs_stat(n, &e) || e.isdir) reply(s, "550 No such file.");
    else reply(s, "213 %lu", (unsigned long)e.size);
  } else if (!strcmp(cmd, "MDTM")) {
    char date[24];
    if (fs_stat(n, &e)) { reply(s, "550 No such file."); return; }
    dos_date(date, sizeof(date), &e, 1);
    reply(s, "213 %s", date);
  }
}

static void command(struct session *s, char *line)
{
  char *arg = line, cmd[8];
  int i;
  while (*arg && *arg != ' ') arg++;
  i = (int)(arg - line);
  if (i > 7) i = 7;
  for (int k = 0; k < i; k++) cmd[k] = (char)upcase(line[k]);
  cmd[i] = 0;
  while (*arg == ' ') arg++;
  s->last_seen = sys_ms();

  if (!strcmp(cmd, "USER")) {
    s->logged = 0;
    if (!cfg.user[0]) { s->logged = 1; reply(s, "230 Logged in."); }
    else { s->user_ok = !strcmp(arg, cfg.user); reply(s, "331 Password required."); }
    return;
  }
  if (!strcmp(cmd, "PASS")) {
    if (s->logged) reply(s, "230 Already logged in.");
    else if (s->user_ok && !strcmp(arg, cfg.pass)) { s->logged = 1; reply(s, "230 Logged in."); }
    else reply(s, "530 Login incorrect.");
    return;
  }
  if (!strcmp(cmd, "QUIT")) {
    reply(s, "221 Goodbye.");
    s->quitting = 1;
    tcp_close(s->ctrl);
    return;
  }
  if (!strcmp(cmd, "AUTH") || !strcmp(cmd, "PBSZ") || !strcmp(cmd, "PROT")) {
    reply(s, "502 TLS is not available.");
    return;
  }
  if (!strcmp(cmd, "SYST")) { reply(s, "215 UNIX Type: L8"); return; }
  if (!strcmp(cmd, "FEAT")) {
    reply(s, "211-Features:");
    reply(s, " MDTM");
    reply(s, " SIZE");
    reply(s, " REST STREAM");
    reply(s, " MLST type*;size*;modify*;");
    reply(s, " EPSV");
    reply(s, " PASV");
    reply(s, "211 End");
    return;
  }
  if (!strcmp(cmd, "OPTS")) { reply(s, "200 OK."); return; }
  if (!strcmp(cmd, "NOOP")) { reply(s, "200 OK."); return; }
  if (!strcmp(cmd, "HELP")) { reply(s, "214 XNETFTP for Atari: passive mode, see FEAT."); return; }
  if (!s->logged) { reply(s, "530 Please log in with USER and PASS."); return; }

  if (!strcmp(cmd, "PWD") || !strcmp(cmd, "XPWD")) {
    reply(s, "257 \"%s\" is the current folder.", s->cwd);
  } else if (!strcmp(cmd, "CWD") || !strcmp(cmd, "XCWD") || !strcmp(cmd, "CDUP") || !strcmp(cmd, "XCUP")) {
    char v[PATH_MAX_V];
    if (cmd[1] == 'D' || cmd[2] == 'U') arg = "..";
    if (path_resolve(s->cwd, arg, v) == 0 && locate(v) == 0 && is_dir(v)) {
      strcpy(s->cwd, v);
      reply(s, "250 Folder is now %s.", v);
    } else
      reply(s, "550 No such folder.");
  } else if (!strcmp(cmd, "TYPE")) {
    reply(s, "200 Type set to %c.", upcase(arg[0]) == 'A' ? 'A' : 'I');
  } else if (!strcmp(cmd, "MODE")) {
    if (upcase(arg[0]) == 'S') reply(s, "200 Mode S."); else reply(s, "504 Only stream mode.");
  } else if (!strcmp(cmd, "STRU")) {
    if (upcase(arg[0]) == 'F') reply(s, "200 Structure F."); else reply(s, "504 Only file structure.");
  } else if (!strcmp(cmd, "PASV")) {
    cmd_pasv(s, 0);
  } else if (!strcmp(cmd, "EPSV")) {
    if (upcase(arg[0]) == 'A') reply(s, "200 EPSV ALL ok.");
    else if (arg[0] && arg[0] != '1') reply(s, "522 Only IPv4, use (1).");
    else cmd_pasv(s, 1);
  } else if (!strcmp(cmd, "PORT") || !strcmp(cmd, "EPRT")) {
    reply(s, "502 Active mode is not supported: use passive mode.");
  } else if (!strcmp(cmd, "LIST")) {
    if (s->xfer != X_NONE) reply(s, "450 A transfer is running.");
    else cmd_list(s, X_LIST, arg);
  } else if (!strcmp(cmd, "NLST")) {
    if (s->xfer != X_NONE) reply(s, "450 A transfer is running.");
    else cmd_list(s, X_NLST, arg);
  } else if (!strcmp(cmd, "MLSD")) {
    if (s->xfer != X_NONE) reply(s, "450 A transfer is running.");
    else cmd_list(s, X_MLSD, arg);
  } else if (!strcmp(cmd, "MLST")) {
    cmd_mlst(s, arg);
  } else if (!strcmp(cmd, "RETR")) {
    if (s->xfer != X_NONE) reply(s, "450 A transfer is running.");
    else cmd_retr(s, arg);
  } else if (!strcmp(cmd, "STOR") || !strcmp(cmd, "APPE")) {
    if (s->xfer != X_NONE) reply(s, "450 A transfer is running.");
    else cmd_stor(s, arg, cmd[0] == 'A');
  } else if (!strcmp(cmd, "REST")) {
    unsigned long r = 0;
    const char *p = arg;
    while (*p >= '0' && *p <= '9') r = r * 10 + (unsigned long)(*p++ - '0');
    s->rest = (uint32_t)r;
    reply(s, "350 Restarting at %lu.", r);
  } else if (!strcmp(cmd, "ABOR")) {
    if (s->xfer != X_NONE) {
      if (s->data) tcp_abort(s->data);
      s->data = NULL;
      xfer_reset(s);
      reply(s, "426 Transfer aborted.");
    }
    reply(s, "226 ABOR done.");
  } else if (!strcmp(cmd, "DELE") || !strcmp(cmd, "MKD") || !strcmp(cmd, "XMKD") ||
             !strcmp(cmd, "RMD") || !strcmp(cmd, "XRMD") || !strcmp(cmd, "RNFR") ||
             !strcmp(cmd, "RNTO") || !strcmp(cmd, "SIZE") || !strcmp(cmd, "MDTM")) {
    cmd_file_op(s, cmd, arg);
  } else if (!strcmp(cmd, "ALLO")) {
    reply(s, "202 No storage allocation needed.");
  } else if (!strcmp(cmd, "STAT")) {
    reply(s, "211-XNETFTP status:");
    reply(s, " Folder %s", s->cwd);
    reply(s, " %s", s->xfer != X_NONE ? s->what : "No transfer");
    reply(s, "211 End.");
  } else if (!strcmp(cmd, "SITE")) {
    char what[8];
    for (i = 0; i < 7 && arg[i] && arg[i] != ' '; i++) what[i] = (char)upcase(arg[i]);
    what[i] = 0;
    if (strcmp(what, "REBOOT")) reply(s, "502 Only SITE REBOOT.");
    else if (!cfg.reboot) reply(s, "504 SITE REBOOT is off: REBOOT=1 in the settings.");
    else {
      int k, busy = 0;
      for (k = 0; k < FTP_SESSIONS; k++) if (sess[k].used && sess[k].xfer != X_NONE) busy = 1;
      if (busy) reply(s, "450 A transfer is running: try again after it.");
      else { reply(s, "200 Restarting the Atari in one second."); reboot_at = sys_ms() | 1; }
    }
  } else {
    reply(s, "502 Command not implemented.");
  }
}

/* --------------------------------------------------- control connection */
static void ctrl_recv(tcp_conn *c, const uint8_t *d, unsigned len)
{
  struct session *s = c->app;
  unsigned i;
  if (!s) return;
  for (i = 0; i < len; i++) {
    uint8_t ch = d[i];
    if (s->iac) { s->iac--; continue; }      /* Telnet IAC sequences (ABOR) */
    if (ch == 255) { s->iac = 1; continue; }
    if (ch == '\r') continue;
    if (ch == '\n') {
      if (s->skip_line) { reply(s, "500 Line too long."); s->skip_line = 0; }
      else if (s->llen) { s->line[s->llen] = 0; command(s, s->line); }
      else reply(s, "500 Empty command.");
      s->llen = 0;
      if (!s->used || s->ctrl != c) return;  /* session ended */
      continue;
    }
    if (s->llen < LINE_MAX_C - 1) s->line[s->llen++] = (char)ch;
    else s->skip_line = 1;
  }
}

static void session_end(struct session *s)
{
  if (s->data) { tcp_abort(s->data); s->data = NULL; }
  xfer_reset(s);
  s->ctrl = NULL;
  s->used = 0;
}

static void ctrl_peer_closed(tcp_conn *c) { tcp_close(c); }

static void ctrl_closed(tcp_conn *c, int err)
{
  struct session *s = c->app;
  (void)err;
  if (s && s->ctrl == c) session_end(s);
}

static void ctrl_sent(tcp_conn *c) { (void)c; }

static const struct tcp_cb ctrl_cb = { ctrl_recv, ctrl_sent, ctrl_peer_closed, ctrl_closed };
static const struct tcp_cb busy_cb = { NULL, NULL, NULL, NULL };

static int ctrl_accept(tcp_conn *c, void *arg)
{
  int i;
  (void)arg;
  for (i = 0; i < FTP_SESSIONS; i++)
    if (!sess[i].used) {
      struct session *s = &sess[i];
      memset(s, 0, sizeof(*s));
      s->used = 1; s->ctrl = c; s->fh = -1;
      strcpy(s->cwd, "/");
      s->last_seen = sys_ms();
      c->cb = &ctrl_cb; c->app = s;
      reply(s, "220 XNETFTP ready (Atari, NetUSBee).");
      return 1;
    }
  c->cb = &busy_cb;
  {
    static const char msg[] = "421 Too many connections, try again later.\r\n";
    tcp_write(c, msg, sizeof(msg) - 1);
  }
  tcp_close(c);
  return 1;
}

/* ---------------------------------------------------------------- API */
int ftpd_start(const struct ftpd_config *c)
{
  memset(sess, 0, sizeof(sess));
  cfg = *c;
  reboot_at = 0;
  if (!cfg.port) cfg.port = 21;
  ctrl_listener = tcp_listen(cfg.port, 0, 0, 0, ctrl_accept, NULL);
  return ctrl_listener ? 0 : -1;
}

void ftpd_stop(void)
{
  int i;
  for (i = 0; i < FTP_SESSIONS; i++)
    if (sess[i].used) {
      tcp_conn *c = sess[i].ctrl;
      session_end(&sess[i]);
      if (c) tcp_abort(c);
    }
  if (ctrl_listener) tcp_unlisten(ctrl_listener);
  ctrl_listener = NULL;
}

void ftpd_account(const struct ftpd_config *c)
{
  strcpy(cfg.user, c->user);
  strcpy(cfg.pass, c->pass);
  cfg.number = c->number;
}

void ftpd_poll(void)
{
  int i;
  static uint32_t polled;
  uint32_t now = sys_ms(), gap = now - polled;
  polled = now;
  for (i = 0; i < FTP_SESSIONS; i++) {
    struct session *s = &sess[i];
    if (!s->used) continue;
    /* we were not running (a program had the machine): that time does not
     * count as idle */
    if (gap > 2000) s->last_seen = now;
    if (s->xfer != X_NONE) { pump(s); s->last_seen = now; }
    else if (now - s->last_seen > IDLE_MS && !s->quitting) {
      reply(s, "421 Idle for too long, closing.");
      s->quitting = 1;
      tcp_close(s->ctrl);
    }
  }
}

int ftpd_reboot_due(void)
{
  return reboot_at && sys_ms() - reboot_at >= 1000;
}

void ftpd_status(struct ftpd_status *st)
{
  int i;
  memset(st, 0, sizeof(*st));
  for (i = 0; i < FTP_SESSIONS; i++)
    if (sess[i].used) {
      st->sessions++;
      if (sess[i].xfer != X_NONE) {
        st->busy = 1;
        snprintf(st->what, sizeof(st->what), "%s", sess[i].what);
        st->bytes = sess[i].bytes;
      }
    }
  if (!st->busy) { snprintf(st->what, sizeof(st->what), "%s", last_what); st->bytes = last_bytes; }
  st->total = total_bytes;
  st->files_in = files_in;
  st->files_out = files_out;
}
