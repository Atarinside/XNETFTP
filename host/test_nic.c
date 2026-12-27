/*
 * XNETFTP - test of the NetUSBee driver (atari/nic_ne.c) against a small
 * in-memory model of the chip, written from the DP8390 / RTL8019AS data
 * sheets.  No network involved.
 * Copyright (c) 2026 Haltero / Abstract.  MIT licence, see LICENSE.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../src/net.h"
#include "../atari/nic_ne.h"

struct net_state net;
static uint32_t clk;
uint32_t sys_ms(void) { return clk++ / 4; }

static uint8_t mem[65536], cr, isr, bnry, curr, pstart, pstop, tpsr, rcr, tcr, dcr, par[6];
static uint16_t rsar, rbcr, tbcr;
static int absent, errors;
static uint8_t sent[1600]; static unsigned sent_len, sent_n;
static const uint8_t mac0[6] = { 0x00, 0x00, 0xA7, 0x12, 0x34, 0x56 };
#define ERR(...) do { errors++; printf("  MODEL: " __VA_ARGS__); puts(""); } while (0)

static void power_on(void)
{
  int i;
  memset(mem, 0xEE, sizeof(mem));
  for (i = 0; i < 6; i++) mem[2*i] = mem[2*i+1] = mac0[i];
  cr = 0x21; isr = 0x80; rcr = tcr = dcr = 0; rbcr = 0;
}
static uint8_t dma_in(void)
{
  uint8_t v;
  if ((cr & 0x38) != 0x08) { ERR("data read without remote read (CR %02x)", cr); return 0xff; }
  if (!rbcr) { ERR("data read past the byte count"); return 0xff; }
  v = mem[rsar++]; if (--rbcr == 0) isr |= 0x40;
  return v;
}
static void dma_out(uint8_t v)
{
  if ((cr & 0x38) != 0x10 || !rbcr) { ERR("bad data write"); return; }
  if (rsar < 0x4000 || rsar >= 0x6000) ERR("write outside the 8-bit memory: %04x", rsar);
  mem[rsar++] = v; if (--rbcr == 0) isr |= 0x40;
}
uint8_t model_read(int r)
{
  if (absent) return 0xff;
  if (r >= 24) { power_on(); return 0; }
  if (r >= 16) return dma_in();
  if (r == 0) return cr;
  if (cr >> 6 == 1) return r == 7 ? curr : r < 7 ? par[r-1] : 0;
  return r == 3 ? bnry : r == 7 ? isr : 0;
}
void model_write(int r, uint8_t v)
{
  if (absent || r >= 24) return;
  if (r >= 16) { dma_out(v); return; }
  if (r == 0) {
    cr = v;
    if (v & 1) isr |= 0x80; else isr &= 0x7f;
    if ((v & 4) && (v & 2)) {
      if (tcr) ERR("transmit in loopback");
      sent_len = tbcr; memcpy(sent, mem + (tpsr << 8), tbcr); sent_n++;
      cr &= ~4; isr |= 2;
    }
    return;
  }
  if (cr >> 6 == 1) { if (r == 7) curr = v; else if (r < 7) par[r-1] = v; return; }
  switch (r) {
  case 1: pstart = v; break;  case 2: pstop = v; if (v > 0x60) ERR("PSTOP above 0x60 in 8-bit mode"); break;
  case 3: bnry = v; break;    case 4: tpsr = v; break;
  case 5: tbcr = (tbcr & 0xff00) | v; break; case 6: tbcr = (tbcr & 0xff) | v << 8; break;
  case 7: isr &= ~v; break;
  case 8: rsar = (rsar & 0xff00) | v; break; case 9: rsar = (rsar & 0xff) | v << 8; break;
  case 10: rbcr = (rbcr & 0xff00) | v; break; case 11: rbcr = (rbcr & 0xff) | v << 8; break;
  case 12: rcr = v; break; case 13: tcr = v; break; case 14: dcr = v; break;
  }
}
void ne_read_block(uint8_t *d, long n) { while (n--) *d++ = dma_in(); }
void ne_write_block(const uint8_t *s, long n) { while (n--) dma_out(*s++); }
long ne_probe_bus(void) { return absent == 2 ? -1 : 0; }
long cache_off(void) { return 0; }
void cache_restore(long c) { (void)c; }

/* a frame arrives from the wire: 1 = stored */
static int wire(const uint8_t *f, unsigned len)
{
  unsigned total = len + 4, pages = (total + 4 + 255) / 256, i, a, freep, next;   /* + CRC */
  freep = bnry >= curr ? bnry - curr : (unsigned)(pstop - pstart) - (curr - bnry);
  if ((cr & 1) || tcr) return 0;
  if (pages > freep) { isr |= 0x10; return 0; }
  next = curr + pages; if (next >= pstop) next -= pstop - pstart;
  a = curr << 8;
  { uint8_t h[4] = { 1, (uint8_t)next, (uint8_t)total, (uint8_t)(total >> 8) };
    for (i = 0; i < total; i++) { mem[a++] = i < 4 ? h[i] : f[i - 4]; if (a == (unsigned)pstop << 8) a = pstart << 8; } }
  curr = (uint8_t)next; isr |= 1;
  return 1;
}
static int fails;
static void check(int ok, const char *w) { printf("  %s %s\n", ok ? "ok  " : "FAIL", w); if (!ok) fails++; }

int main(void)
{
  uint8_t mac[6] = { 0 }, f[8][1514], b[1534];
  unsigned len[8]; int i, j, bad = 0, wraps = 0, n;
  absent = 1; check(nic_open(mac, 30) == -1, "no card (bus floats)");
  absent = 2; check(nic_open(mac, 30) == -1, "no card (bus error)");
  absent = 0; power_on(); memset(mac, 0, 6);
  check(nic_open(mac, 30) == 0 && !memcmp(mac, mac0, 6), "card found, address read from the PROM");
  check(!memcmp(par, mac0, 6) && rcr == 4 && tcr == 0 && dcr == 0x48 && (cr & 3) == 2, "chip programmed");
  check(nic_recv(b, sizeof(b)) == 0, "nothing received at first");
  srand(1);
  for (i = 0; i < 2000; i++) {               /* transmit */
    unsigned l = 60 + rand() % 1455;
    for (j = 0; j < (int)l; j++) b[j] = rand();
    nic_send(b, l);
    if (sent_len != l || memcmp(sent, b, l)) bad++;
  }
  check(!bad && sent_n == 2000, "2000 frames sent intact");
  for (i = 0; i < 20000; i++) {              /* receive, bursts of 1 to 4 */
    int burst = 1 + rand() % 4, k, got = 0;
    for (k = 0; k < burst; k++) {
      len[k] = i % 5 ? 60 + rand() % 1455 : 1514;
      for (j = 0; j < (int)len[k]; j++) f[k][j] = rand();
      n = curr; if (!wire(f[k], len[k])) { bad++; printf("not stored, burst %d\n", burst); }
      if (curr < n) wraps++;
    }
    for (k = 0; k < burst; k++) {
      n = nic_recv(b, sizeof(b));
      if (n != (int)len[k] || memcmp(b, f[k], len[k])) bad++; else got++;
    }
    if (nic_recv(b, sizeof(b))) bad++;
    if (bad > 5) break;
  }
  printf("       %d ring wraps\n", wraps);
  check(!bad && wraps > 1000, "frames received intact, bursts of up to 4");
  for (i = 0; i < 12; i++) wire(f[0], 1514);  /* overflow */
  for (i = 0; i < 20; i++) nic_recv(b, sizeof(b));
  j = wire(f[1], 900); n = nic_recv(b, sizeof(b));
  check(j && n == 900 && !memcmp(b, f[1], 900), "works again after an overflow");
  check(net.rx_dropped > 0, "overflow counted");
  check(!errors, "no illegal access to the chip");
  printf("%d failure(s)\n", fails);
  return fails != 0;
}
