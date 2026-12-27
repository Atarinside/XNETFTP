/*
 * XNETFTP - network card driver: RTL8019AS (NE2000 / DP8390) of the
 * NetUSBee and EtherNEC cartridges, 8-bit, polled.
 *
 * Copyright (c) 2026 Haltero / Abstract.  MIT licence, see LICENSE.
 *
 * Written from the DP8390 / RTL8019AS data sheets and the published
 * description of the cartridge port wiring.
 * Everything here runs in supervisor mode.
 */
#include <string.h>
#include "../src/net.h"
#include "nic_ne.h"

extern void ne_read_block(uint8_t *dst, long count);
extern void ne_write_block(const uint8_t *src, long count);
extern long ne_probe_bus(void);
extern long cache_off(void);
extern void cache_restore(long cacr);

#ifdef NE_TEST                             /* host/test_nic.c: a chip model */
uint8_t model_read(int reg);
void model_write(int reg, uint8_t v);
#define RD(r)    model_read(r)
#define WR(r,v)  model_write((r), (uint8_t)(v))
#else
#define RD(r)    (*(volatile uint8_t *)(0x00FA0000UL + ((unsigned long)(r) << 9)))
#define WR(r,v)  ((void)*(volatile uint8_t *)(0x00FB0000UL + ((unsigned long)(r) << 9) \
                                              + ((unsigned long)(uint8_t)(v) << 1)))
#endif
/* registers, page 0 */
#define R_CR     0
#define R_PSTART 1
#define R_PSTOP  2
#define R_BNRY   3
#define R_TPSR   4
#define R_TBCR0  5
#define R_TBCR1  6
#define R_ISR    7
#define R_RSAR0  8
#define R_RSAR1  9
#define R_RBCR0  10
#define R_RBCR1  11
#define R_RCR    12
#define R_TCR    13
#define R_DCR    14
#define R_IMR    15
#define R_RESET  31
/* page 1 */
#define R1_PAR0  1
#define R1_CURR  7
#define R1_MAR0  8

#define ISR_OVW  0x10
#define ISR_RDC  0x40
#define ISR_RST  0x80

/* Card memory, in 256-byte pages.  The data sheet limits the ring to
 * page 0x60 when the chip is used in 8-bit mode, as it is here. */
#define TX_PAGE  0x40
#define RX_START 0x46
#define RX_STOP  0x60

static int is_030;
static int ready;
static uint8_t next_page;
static uint8_t saved_mac[6];

unsigned nic_rx_frames(void) { return (RX_STOP - RX_START) / 6; }

static void wait_ms(unsigned ms)
{
  uint32_t t = sys_ms();
  while (sys_ms() - t < ms + 5) ;          /* the clock ticks every 5 ms */
}

static int wait_isr(uint8_t bit)
{
  unsigned n = 20000;
  while (!(RD(R_ISR) & bit)) if (--n == 0) return 0;
  return 1;
}

static void dma_setup(uint16_t addr, unsigned len, uint8_t cmd)
{
  WR(R_CR, 0x22);                          /* page 0, running, no DMA */
  WR(R_ISR, ISR_RDC);
  WR(R_RBCR0, len); WR(R_RBCR1, len >> 8);
  WR(R_RSAR0, addr); WR(R_RSAR1, addr >> 8);
  WR(R_CR, cmd);
}

static void dma_read(uint16_t addr, uint8_t *dst, unsigned len)
{
  dma_setup(addr, len, 0x0a);
  ne_read_block(dst, (long)len);
  wait_isr(ISR_RDC);
  WR(R_ISR, ISR_RDC);
}

static void ring_reset(void)
{
  WR(R_CR, 0x21);                          /* stop */
  WR(R_BNRY, RX_START);
  WR(R_ISR, 0x7f);
  WR(R_CR, 0x61);                          /* page 1 */
  WR(R1_CURR, RX_START + 1);
  WR(R_CR, 0x22);
  next_page = RX_START + 1;
}

static void chip_setup(const uint8_t *mac)
{
  int i;
  WR(R_CR, 0x21);
  WR(R_DCR, 0x48);                         /* bytes, FIFO 8, normal */
  WR(R_RBCR0, 0); WR(R_RBCR1, 0);
  WR(R_RCR, 0x20);                         /* monitor: receive nothing */
  WR(R_TCR, 0x02);                         /* loopback */
  WR(R_PSTART, RX_START); WR(R_PSTOP, RX_STOP);
  WR(R_BNRY, RX_START);
  WR(R_TPSR, TX_PAGE);
  WR(R_IMR, 0);                            /* no interrupt line: polled */
  WR(R_CR, 0x61);
  for (i = 0; i < 6; i++) WR(R1_PAR0 + i, mac[i]);
  for (i = 0; i < 8; i++) WR(R1_MAR0 + i, 0);
  ring_reset();
  WR(R_TCR, 0);                            /* on the wire */
  WR(R_RCR, 0x04);                         /* our address + broadcast */
}

static int mac_ok(const uint8_t *m)
{
  int i, z = 0, f = 0;
  for (i = 0; i < 6; i++) { z |= m[i]; f |= (uint8_t)~m[i]; }
  return z && f && !(m[0] & 1);
}

int nic_open(uint8_t *mac, long cpu)
{
  uint8_t prom[12], chk[4], pat[4];
  int i, twice = 1;
  long cacr = 0;
  static const uint8_t fallback[6] = { 0x02, 0x41, 0x54, 0x41, 0x52, 0x49 };

  is_030 = (cpu == 30);
  ready = 0;
  if (ne_probe_bus()) return -1;
  if (is_030) cacr = cache_off();

  i = RD(R_RESET);                         /* reset the chip */
  WR(R_RESET, i);
  wait_ms(10);
  if (!wait_isr(ISR_RST)) goto absent;
  WR(R_CR, 0x21);
  wait_ms(2);
  if ((RD(R_CR) & 0x3f) != 0x21) goto absent;

  /* the memory must keep what we write: a real check of the DMA path */
  WR(R_DCR, 0x48);
  WR(R_RCR, 0x20);
  WR(R_TCR, 0x02);
  pat[0] = 0x4e; pat[1] = 0xa5; pat[2] = 0x5a; pat[3] = 0xff;
  dma_setup(TX_PAGE << 8, 4, 0x12);
  ne_write_block(pat, 4);
  wait_isr(ISR_RDC);
  dma_read(TX_PAGE << 8, chk, 4);
  if (memcmp(pat, chk, 4)) goto absent;

  /* station address: in the PROM, each byte twice on most cards */
  dma_read(0, prom, 12);
  for (i = 0; i < 12; i += 2) if (prom[i] != prom[i + 1]) twice = 0;
  if (!mac_ok(mac)) {                      /* none given by the user */
    for (i = 0; i < 6; i++) mac[i] = prom[twice ? i * 2 : i];
    if (!mac_ok(mac)) memcpy(mac, fallback, 6);
  }
  memcpy(saved_mac, mac, 6);
  chip_setup(mac);
  ready = 1;
  if (is_030) cache_restore(cacr);
  return 0;

absent:
  if (is_030) cache_restore(cacr);
  return -1;
}

void nic_close(void)
{
  long cacr = 0;
  if (!ready) return;
  if (is_030) cacr = cache_off();
  WR(R_CR, 0x21);
  if (is_030) cache_restore(cacr);
  ready = 0;
}

int nic_send(const uint8_t *frame, unsigned len)
{
  unsigned n = 20000;
  long cacr = 0;
  int ok = 1;
  if (!ready) return -1;
  if (is_030) cacr = cache_off();
  /* the previous frame must have left the single transmit buffer */
  while (RD(R_CR) & 0x04) if (--n == 0) { chip_setup(saved_mac); break; }
  dma_setup(TX_PAGE << 8, len, 0x12);
  ne_write_block(frame, (long)len);
  if (!wait_isr(ISR_RDC)) ok = 0;
  WR(R_ISR, ISR_RDC);
  if (ok) {
    WR(R_TPSR, TX_PAGE);
    WR(R_TBCR0, len); WR(R_TBCR1, len >> 8);
    WR(R_CR, 0x26);                        /* transmit */
  }
  if (is_030) cache_restore(cacr);
  return ok ? (int)len : -1;
}

int nic_recv(uint8_t *frame, unsigned max)
{
  uint8_t hdr[4], curr;
  unsigned len = 0, first;
  uint16_t addr;
  long cacr = 0;
  if (!ready) return 0;
  if (is_030) cacr = cache_off();

  if (RD(R_ISR) & ISR_OVW) {               /* the ring overflowed */
    WR(R_CR, 0x21);
    wait_ms(2);
    chip_setup(saved_mac);                 /* start again, TCP resends */
    net.rx_dropped++;
    goto out;
  }
  WR(R_CR, 0x62);                          /* page 1 */
  curr = RD(R1_CURR);
  WR(R_CR, 0x22);
  if (curr == next_page) goto out;         /* nothing waiting */

  dma_read((uint16_t)(next_page << 8), hdr, 4);
  len = hdr[2] | ((unsigned)hdr[3] << 8);  /* header included */
  if (!(hdr[0] & 1) || hdr[1] < RX_START || hdr[1] >= RX_STOP ||
      len < 4 + ETH_HDR || len > 4 + ETH_FRAME_MAX || len - 4 > max) {
    net.rx_dropped++;
    ring_reset();
    len = 0;
    goto out;
  }
  len -= 4;
  addr = (uint16_t)((next_page << 8) + 4);
  first = (unsigned)((RX_STOP << 8) - addr);
  if (first >= len)
    dma_read(addr, frame, len);
  else {                                   /* the frame wraps in the ring */
    dma_read(addr, frame, first);
    dma_read(RX_START << 8, frame + first, len - first);
  }
  next_page = hdr[1];
  WR(R_BNRY, next_page == RX_START ? RX_STOP - 1 : next_page - 1);
out:
  if (is_030) cache_restore(cacr);
  return (int)len;
}
