/*
 * XNETFTP - self test without any network: a tiny FTP client talks to the
 * server through memory.  Runs on the Atari (XTEST.TOS: 68000 code and
 * GEMDOS) and on a PC.
 * Copyright (c) 2026 Haltero / Abstract.  MIT licence, see LICENSE.
 */
#include <stdio.h>
#include <string.h>
#include <stdarg.h>
#include "../src/net.h"
#include "../src/tcp.h"
#include "../src/ftpd.h"
#ifdef __atarist__
#include <osbind.h>
static uint32_t later;                       /* to jump in time */
uint32_t sys_ms(void) { return *(volatile uint32_t *)0x4ba * 5 + later; }
static short log_h;
static void out(const char *s) { Cconws(s); Cconws("\r\n"); Fwrite(log_h, strlen(s), s); Fwrite(log_h, 2L, "\r\n"); }
#else
#include <time.h>
static uint32_t later;
uint32_t sys_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000 + t.tv_nsec / 1000000 + later; }
static void out(const char *s) { puts(s); }
#endif
void sys_log(const char *f, ...) { (void)f; }
unsigned nic_rx_frames(void) { return 4; }

#define SRV IP4(10,0,0,2)
#define CLI IP4(10,0,0,1)
static const uint8_t cmac[6] = { 2,0,0,0,0,1 };

/* frames from the client to the server */
#define QN 24
static struct { unsigned len; uint8_t f[1520]; } q[QN];
static int qh, qt, fails;
int nic_recv(uint8_t *f, unsigned max)
{
  unsigned n;
  if (qh == qt) return 0;
  n = q[qh].len; memcpy(f, q[qh].f, n); qh = (qh + 1) % QN;
  return (int)n;
}
struct cl { int st; uint16_t lp, rp; uint32_t nxt, una, rcv; uint16_t wnd; int fin;
            void (*rx)(const uint8_t *, unsigned); };
static struct cl ctl, dat;
static uint16_t csum(const uint8_t *seg, unsigned len)
{
  uint8_t ph[12]; put32(ph, CLI); put32(ph + 4, SRV); ph[8] = 0; ph[9] = 6; put16(ph + 10, len);
  return net_csum(net_csum_add(0, ph, 12), seg, len);
}
static void seg(struct cl *c, uint8_t fl, const uint8_t *d, unsigned n)
{
  uint8_t *f = q[qt].f, *ip = f + 14, *t = f + 34;
  memcpy(f, net.cfg.mac, 6); memcpy(f + 6, cmac, 6); put16(f + 12, 0x800);
  memset(ip, 0, 40);
  ip[0] = 0x45; put16(ip + 2, 40 + n); ip[8] = 64; ip[9] = 6; put32(ip + 12, CLI); put32(ip + 16, SRV);
  put16(ip + 10, net_csum(0, ip, 20));
  put16(t, c->lp); put16(t + 2, c->rp); put32(t + 4, c->nxt); put32(t + 8, c->rcv);
  t[12] = 0x50; t[13] = fl; put16(t + 14, 8192);
  memcpy(t + 20, d, n);
  put16(t + 16, csum(t, 20 + n));
  q[qt].len = 54 + n < 60 ? 60 : 54 + n;
  qt = (qt + 1) % QN;
  c->nxt += n + ((fl & 3) ? 1 : 0);
}
int nic_send(const uint8_t *f, unsigned len)
{
  const uint8_t *ip = f + 14, *t = f + 34;
  unsigned n, hl; struct cl *c; uint8_t fl;
  if (get16(f + 12) != 0x800 || ip[9] != 6) return (int)len;
  n = get16(ip + 2) - 20;
  { uint8_t ph[12]; put32(ph, SRV); put32(ph + 4, CLI); ph[8] = 0; ph[9] = 6; put16(ph + 10, n);
    if (net_csum(0, ip, 20) || net_csum(net_csum_add(0, ph, 12), t, n)) { out("FAIL checksum"); fails++; } }
  c = get16(t + 2) == ctl.lp ? &ctl : &dat;
  if (get16(t + 2) != c->lp) return (int)len;
  hl = (t[12] >> 4) * 4; fl = t[13]; n -= hl;
  if (fl & 4) { c->st = -1; return (int)len; }
  c->wnd = get16(t + 14);
  if (fl & 2) { c->rcv = get32(t + 4) + 1; c->una = get32(t + 8); c->st = 2; seg(c, 0x10, t, 0); return (int)len; }
  if (fl & 16) c->una = get32(t + 8);
  if ((n || (fl & 1)) && get32(t + 4) == c->rcv) {
    c->rcv += n; if (n && c->rx) c->rx(t + hl, n);
    if (fl & 1) { c->rcv++; c->fin = 1; }
    seg(c, 0x10, t, 0);
  } else if (n || (fl & 1)) seg(c, 0x10, t, 0);   /* a repeat: acknowledge again */
  return (int)len;
}
static void step(void) { net_poll(); net_timers(); ftpd_poll(); }
static uint16_t lport = 3000;
static int copen(struct cl *c, uint16_t port, void (*rx)(const uint8_t *, unsigned))
{
  uint32_t t = sys_ms();
  memset(c, 0, sizeof(*c));
  c->lp = lport++; c->rp = port; c->nxt = 1000; c->rx = rx; c->st = 1;
  seg(c, 2, cmac, 0);
  while (c->st == 1 && sys_ms() - t < 5000) step();
  return c->st == 2;
}
static char rep[600]; static unsigned rl;
static void ctl_rx(const uint8_t *d, unsigned n) { if (rl + n < sizeof(rep)) { memcpy(rep + rl, d, n); rl += n; rep[rl] = 0; } }
static int code(void)
{                                            /* a complete reply: "NNN " line */
  char *p = rep, *e;
  while ((e = strstr(p, "\r\n"))) { if (p[0] >= '1' && p[0] <= '5' && p[3] == ' ') return (p[0]-'0')*100+(p[1]-'0')*10+p[2]-'0'; p = e + 2; }
  return 0;
}
static int waitrep(void) { uint32_t t = sys_ms(); int c; while (!(c = code()) && sys_ms() - t < 20000) step(); return c; }
static int cmd(const char *s) { char b[200]; rl = 0; rep[0] = 0; sprintf(b, "%s\r\n", s); seg(&ctl, 0x18, (uint8_t *)b, strlen(b)); return waitrep(); }
static void check(int ok, const char *w) { char b[700]; sprintf(b, "%s %s", ok ? "ok  " : "FAIL", w); out(b); if (!ok) { fails++; out(rep); } }

#define BIG 300007UL
static uint32_t got, wrong; static char list[1500];
static uint8_t pat(uint32_t i) { return (uint8_t)(i * 7 + (i >> 8) * 13 + (i >> 16)); }
static void rx_big(const uint8_t *d, unsigned n) { while (n--) if (*d++ != pat(got++)) wrong++; }
static void rx_list(const uint8_t *d, unsigned n) { while (n-- && got < sizeof(list) - 1) list[got++] = *d++; list[got] = 0; }
static int pasv(void (*rx)(const uint8_t *, unsigned))
{
  char *p; unsigned port = 0; got = wrong = 0;
  if (cmd("EPSV") != 229 || !(p = strstr(rep, "|||"))) return 0;
  for (p += 3; *p >= '0' && *p <= '9'; p++) port = port * 10 + *p - '0';
  return copen(&dat, port, rx);
}
static int receive(const char *c, void (*rx)(const uint8_t *, unsigned))
{
  uint32_t t = sys_ms();
  if (!pasv(rx) || cmd(c) != 150) return 0;
  while (!dat.fin && sys_ms() - t < 60000) step();
  if (!strstr(rep, "226")) { rl = 0; rep[0] = 0; if (waitrep() != 226) return 0; }
  seg(&dat, 0x11, cmac, 0); step();
  return dat.fin;
}
static int store(const char *c, uint32_t size)
{
  static uint8_t b[1460]; uint32_t i = 0; unsigned n, k;
  if (!pasv(NULL) || cmd(c) != 150) return 0;
  while (i < size) {
    if (dat.nxt - dat.una >= dat.wnd - 1460U + 1) { step(); if (dat.st < 0) return 0; continue; }
    n = size - i > 1460 ? 1460 : (unsigned)(size - i);
    for (k = 0; k < n; k++) b[k] = pat(i + k);
    seg(&dat, 0x10, b, n); i += n; step();
  }
  rl = 0; rep[0] = 0;
  seg(&dat, 0x11, b, 0);
  return waitrep() == 226;
}
static long run(void)
{
  struct net_config nc; struct ftpd_config fc; uint32_t t; char b[100];
  memset(&nc, 0, sizeof(nc)); memset(&fc, 0, sizeof(fc));
  memcpy(nc.mac, "\2\0\0\0\0\2", 6); nc.ip = SRV; nc.mask = IP4(255,255,255,0);
  strcpy(fc.user, "greg"); strcpy(fc.pass, "falcon");
  net_init(&nc); ftpd_start(&fc);
  ctl.lp = 0;
  rl = 0;
  if (!copen(&ctl, 21, ctl_rx)) { out("FAIL connect"); return 1; }
  check(waitrep() == 220, "connect");
  check(cmd("USER greg") == 331 && cmd("PASS no") == 530, "wrong password refused");
  check(cmd("USER greg") == 331 && cmd("PASS falcon") == 230, "login");
  strcpy(fc.pass, "other"); ftpd_account(&fc);
  check(cmd("USER greg") == 331 && cmd("PASS falcon") == 530 && cmd("USER greg") == 331 && cmd("PASS other") == 230, "password changed");
  fc.user[0] = 0; ftpd_account(&fc);
  check(cmd("USER anyone") == 230, "free access");
  check(cmd("") == 500, "empty line answered");
  check(cmd("CWD /C") == 250, "CWD /C");
  check(cmd("MKD XTST") == 257 && cmd("CWD XTST") == 250, "MKD + CWD");
  t = sys_ms(); check(store("STOR BIG.DAT", BIG), "STOR 300 KB"); t = sys_ms() - t;
  sprintf(b, "     %lu KB/s", (unsigned long)(BIG / 1024 * 1000 / (t + 1))); out(b);
  check(cmd("SIZE BIG.DAT") == 213 && strstr(rep, "300007"), "SIZE");
  t = sys_ms(); check(receive("RETR BIG.DAT", rx_big) && got == BIG && !wrong, "RETR, contents identical"); t = sys_ms() - t;
  sprintf(b, "     %lu KB/s", (unsigned long)(BIG / 1024 * 1000 / (t + 1))); out(b);
  check(cmd("REST 200001") == 350 && receive("RETR BIG.DAT", rx_list) && got == sizeof(list) - 1
        && (uint8_t)list[0] == pat(200001) && (uint8_t)list[5] == pat(200006), "REST");
  check(cmd("MDTM BIG.DAT") == 213, "MDTM"); out(rep);
  check(cmd("MKD SUB") == 257 && receive("MLSD", rx_list) && strstr(list, "type=file;size=300007;") &&
        strstr(list, "type=dir;") && strstr(list, " SUB\r\n"), "MLSD"); out(list);
  check(receive("LIST", rx_list) && strstr(list, "300007") && strstr(list, "drwx"), "LIST"); out(list);
  check(store("STOR DEL.TXT", 100) && cmd("DELE DEL.TXT") == 250, "DELE");
#ifdef __atarist__
  store("STOR RO.TXT", 100); Fattrib("C:\\XTST\\RO.TXT", 1, 1);
#else
  store("STOR RO.TXT", 100);
#endif
  check(cmd("DELE RO.TXT") == 250 && cmd("SIZE RO.TXT") == 550, "DELE of a read-only file");
  check(store("STOR A b.v2.txt", 50) && receive("MLSD", rx_list) && (strstr(list, " A_b_v2.txt\r\n") || strstr(list, " A_B_V2.TXT\r\n"))
        && cmd("DELE A b.v2.txt") == 250 && cmd("SIZE A_b_v2.txt") == 550, "names with spaces and dots");
  check(cmd("MKD My dir") == 257 && cmd("CWD /C/XTST/My dir") == 250 && store("STOR x y", 9) && cmd("DELE x_y") == 250
        && cmd("CWD ..") == 250 && cmd("RMD My dir") == 250, "folder with a space");
#ifdef __atarist__
  check(cmd("MKD ALongFolderName") == 257 && strstr(rep, "\"/C/XTST/ALONGFOL\""), "MKD tells the real name"); out(rep);
  check(cmd("CWD ALongFolderName") == 250 && strstr(rep, "/ALONGFOL.") && cmd("CWD ..") == 250 && cmd("RMD ALONGFOL") == 250, "CWD too");
#endif
  check(store("STOR Rick Dangerous 1.zip", 100) && store("STOR Rick Dangerous 2.zip", 200) && strstr(rep, "Stored as "), "long names, replaced"); out(rep);
  cmd("DELE Rick Dangerous 1.zip"); cmd("DELE Rick Dangerous 2.zip");
  fc.number = 1; ftpd_account(&fc);
  check(store("STOR Rick Dangerous 1.zip", 100) && strstr(rep, " RICK_DAN.ZIP"), "long names, numbered: the first"); out(rep);
  check(store("STOR Rick Dangerous 2.zip", 200) && strstr(rep, " RICK_D~1.ZIP"), "the second"); out(rep);
  check(store("STOR Rick Dangerous 2.zip", 300) && strstr(rep, " RICK_D~2.ZIP"), "a new version"); out(rep);
  check(cmd("SIZE RICK_DAN.ZIP") == 213 && strstr(rep, " 100") && cmd("SIZE RICK_D~1.ZIP") == 213 && strstr(rep, " 200"), "nothing replaced");
  check(cmd("SIZE Rick Dangerous 2.zip") == 213 && strstr(rep, " 300") && cmd("SIZE Rick Dangerous 1.zip") == 213 && strstr(rep, " 100"), "long names still understood");
  check(cmd("DELE Rick Dangerous 3.zip") == 550, "unknown long name: nothing deleted"); out(rep);
  for (int i = 3; i < 11; i++) store("STOR Rick Dangerous 2.zip", 10);
  check(strstr(rep, " RICK_~10.ZIP") != NULL, "ten and more"); out(rep);
  check(cmd("DELE RICK_D~3.ZIP") == 250 && store("STOR Rick Dangerous 9.zip", 10) && strstr(rep, " RICK_~11.ZIP"), "numbers only grow");
  check(store("STOR SHORT.TXT", 10) && store("STOR SHORT.TXT", 20) && strstr(rep, "complete") && cmd("SIZE SHORT.TXT") == 213 && strstr(rep, " 20"), "short name: replaced");
  check(store("STOR a b", 10) && store("STOR a b", 10) && strstr(rep, " A_B~1 "), "no extension"); out(rep);
  check(pasv(NULL) && cmd("STOR Broken one.txt") == 150, "an upload that breaks..."); seg(&dat, 0x14, cmac, 0); step(); step(); rl = 0;
  check(cmd("NOOP") > 0 && store("STOR Broken one.txt", 10) && strstr(rep, " BROKEN_O.TXT"), "...starts again under the same name"); out(rep);
  cmd("DELE RICK_DAN.ZIP"); cmd("DELE SHORT.TXT"); cmd("DELE A_B"); cmd("DELE A_B~1"); cmd("DELE BROKEN_O.TXT");
  for (int i = 1; i < 12; i++) { char c[30]; sprintf(c, i < 10 ? "DELE RICK_D~%d.ZIP" : "DELE RICK_~%d.ZIP", i); cmd(c); }
  fc.number = 0; ftpd_account(&fc);
  step(); later += 3600000UL; step();
  check(cmd("NOOP") == 200, "still connected after an hour without running");
  check(pasv(NULL) && cmd("RETR BIG.DAT") == 150 && cmd("DELE BIG.DAT") == 450, "file in use kept");
  cmd("ABOR");
  check(cmd("RNFR BIG.DAT") == 350 && cmd("RNTO SUB/MOVED.DAT") == 250, "rename + move");
  check(cmd("RMD SUB") == 550, "RMD of a folder in use refused");
  check(cmd("DELE SUB/MOVED.DAT") == 250 && cmd("RMD SUB") == 250, "DELE + RMD");
  check(cmd("CWD /") == 250 && receive("MLSD", rx_list) && strstr(list, " C\r\n") && !strstr(list, " A\r\n"), "drives"); out(list);
  check(cmd("RMD /C/XTST") == 250, "clean up");
  check(cmd("QUIT") == 221, "QUIT");
  sprintf(b, "%d failure(s)", fails); out(b);
  return fails;
}
int main(void)
{
#ifdef __atarist__
  long ssp; log_h = (short)Fcreate("C:\\RESULT.TXT", 0);
  ssp = Super(0L); run(); SuperToUser((void *)ssp);
  Fclose(log_h);
  return 0;
#else
  return (int)run();
#endif
}
