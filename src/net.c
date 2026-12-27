/*
 * XNETFTP - Ethernet, ARP (RFC 826), IPv4 (RFC 791), ICMP echo (RFC 792)
 * and UDP (RFC 768).
 *
 * Copyright (c) 2026 Haltero / Abstract.  MIT licence, see LICENSE.
 */
#include <string.h>
#include "net.h"
#include "tcp.h"

struct net_state net;

static uint8_t rxbuf[ETH_FRAME_MAX + 16] __attribute__((aligned(4)));
static uint8_t txbuf[ETH_FRAME_MAX + 16] __attribute__((aligned(4)));
static uint8_t arpbuf[64];
static uint16_t ip_ident = 1;

static const uint8_t bcast_mac[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };

#define ETHTYPE_IP  0x0800
#define ETHTYPE_ARP 0x0806

uint8_t *net_txbuf(void) { return txbuf; }

/* --------------------------------------------------------- checksum */
uint32_t net_csum_add(uint32_t sum, const uint8_t *p, unsigned len)
{
#ifdef __mc68000__
  extern uint32_t csum_even(const void *p, long bytes);
  if (len >= 32 && !((unsigned long)p & 1)) {
    unsigned n = len & ~1u;
    sum += csum_even(p, (long)n);
    p += n; len -= n;
  }
#endif
  while (len > 1) { sum += ((uint32_t)p[0] << 8) | p[1]; p += 2; len -= 2; }
  if (len) sum += (uint32_t)p[0] << 8;
  return sum;
}

uint16_t net_csum(uint32_t sum, const uint8_t *p, unsigned len)
{
  sum = net_csum_add(sum, p, len);
  while (sum >> 16) sum = (sum & 0xffff) + (sum >> 16);
  return (uint16_t)~sum;
}

/* -------------------------------------------------------------- ARP */
struct arp_entry {
  ip4_t    ip;
  uint8_t  mac[6];
  uint8_t  valid;          /* 0 free, 1 resolved, 2 request sent */
  uint32_t stamp;          /* when resolved / last request       */
};
static struct arp_entry arp_tab[ARP_ENTRIES];

#define ARP_MAX_AGE   (10UL * 60 * 1000)   /* forget after 10 minutes  */
#define ARP_RETRY_MS  500

static struct arp_entry *arp_find(ip4_t ip)
{
  int i;
  for (i = 0; i < ARP_ENTRIES; i++)
    if (arp_tab[i].valid && arp_tab[i].ip == ip) return &arp_tab[i];
  return NULL;
}

static struct arp_entry *arp_slot(ip4_t ip)
{
  struct arp_entry *e = arp_find(ip), *old = &arp_tab[0];
  int i;
  if (e) return e;
  for (i = 0; i < ARP_ENTRIES; i++) {
    if (!arp_tab[i].valid) return &arp_tab[i];
    if ((int32_t)(arp_tab[i].stamp - old->stamp) < 0) old = &arp_tab[i];
  }
  return old;                         /* reuse the oldest entry */
}

static void arp_learn(ip4_t ip, const uint8_t *mac)
{
  struct arp_entry *e;
  if (ip == 0) return;
  e = arp_slot(ip);
  e->ip = ip;
  memcpy(e->mac, mac, 6);
  e->valid = 1;
  e->stamp = sys_ms();
}

static void arp_send(uint16_t op, const uint8_t *dmac, ip4_t dip, const uint8_t *tmac)
{
  uint8_t *f = arpbuf, *a = f + ETH_HDR;
  memcpy(f, dmac, 6);
  memcpy(f + 6, net.cfg.mac, 6);
  put16(f + 12, ETHTYPE_ARP);
  put16(a + 0, 1);             /* Ethernet          */
  put16(a + 2, ETHTYPE_IP);
  a[4] = 6; a[5] = 4;
  put16(a + 6, op);
  memcpy(a + 8, net.cfg.mac, 6);
  put32(a + 14, net.ip);
  memcpy(a + 18, tmac, 6);
  put32(a + 24, dip);
  memset(a + 28, 0, 60 - ETH_HDR - 28);   /* pad to the Ethernet minimum */
  nic_send(f, 60);
  net.tx_frames++;
}

static void arp_input(const uint8_t *a, unsigned len)
{
  uint16_t op;
  ip4_t sip, tip;
  if (len < 28 || get16(a) != 1 || get16(a + 2) != ETHTYPE_IP || a[4] != 6 || a[5] != 4)
    return;
  op  = get16(a + 6);
  sip = get32(a + 14);
  tip = get32(a + 24);
  if (!net.up || tip != net.ip) {
    /* not for us: still refresh an entry we already have */
    if (arp_find(sip) && arp_find(sip)->valid == 1) arp_learn(sip, a + 8);
    return;
  }
  arp_learn(sip, a + 8);
  if (op == 1)                                  /* request -> reply */
    arp_send(2, a + 8, sip, a + 8);
}

/* the MAC for a next hop, or NULL after sending an ARP request */
static const uint8_t *arp_resolve(ip4_t hop)
{
  struct arp_entry *e = arp_find(hop);
  uint32_t now = sys_ms();
  static const uint8_t zero[6] = { 0 };
  if (e && e->valid == 1) {
    if (now - e->stamp < ARP_MAX_AGE) return e->mac;
    e->valid = 2;                               /* too old: ask again */
    e->stamp = now - ARP_RETRY_MS;
  }
  if (!e) {
    e = arp_slot(hop);
    e->ip = hop; e->valid = 2; e->stamp = now - ARP_RETRY_MS;
  }
  if (now - e->stamp >= ARP_RETRY_MS) {
    e->stamp = now;
    arp_send(1, bcast_mac, hop, zero);
  }
  return NULL;
}

/* --------------------------------------------------------------- IP */
static void ip_header(uint8_t *ip, ip4_t src, ip4_t dst, uint8_t proto, unsigned payload)
{
  ip[0] = 0x45; ip[1] = 0;
  put16(ip + 2, (uint16_t)(IP_HDR + payload));
  put16(ip + 4, ip_ident++);
  put16(ip + 6, 0x4000);                        /* don't fragment */
  ip[8] = 64; ip[9] = proto;
  put16(ip + 10, 0);
  put32(ip + 12, src);
  put32(ip + 16, dst);
  put16(ip + 10, net_csum(0, ip, IP_HDR));
}

static int eth_out(uint8_t *frame, const uint8_t *dmac, unsigned iplen)
{
  unsigned len = ETH_HDR + iplen;
  memcpy(frame, dmac, 6);
  memcpy(frame + 6, net.cfg.mac, 6);
  put16(frame + 12, ETHTYPE_IP);
  if (len < 60) { memset(frame + len, 0, 60 - len); len = 60; }
  net.tx_frames++;
  return nic_send(frame, len);
}

int ip_send(ip4_t dst, uint8_t proto, uint8_t *frame, unsigned payload_len)
{
  const uint8_t *mac;
  ip4_t hop;
  if (!net.up) return -1;
  if (dst == 0xffffffffUL || dst == (net.ip | ~net.mask))
    mac = bcast_mac;
  else {
    hop = ((dst ^ net.ip) & net.mask) == 0 ? dst : net.gw;
    if (hop == 0) return -1;
    mac = arp_resolve(hop);
    if (!mac) return -1;                        /* resolving: caller retries */
  }
  ip_header(frame + ETH_HDR, net.ip, dst, proto, payload_len);
  return eth_out(frame, mac, IP_HDR + payload_len);
}

/* broadcast with an explicit source address (DHCP, before we have one) */
int ip_send_bcast(uint8_t proto, uint8_t *frame, unsigned payload_len, ip4_t src)
{
  ip_header(frame + ETH_HDR, src, 0xffffffffUL, proto, payload_len);
  return eth_out(frame, bcast_mac, IP_HDR + payload_len);
}

/* ------------------------------------------------------------- ICMP */
static void icmp_input(ip4_t src, const uint8_t *ic, unsigned len)
{
  uint8_t *out = txbuf + ETH_HDR + IP_HDR;
  if (len < 8 || ic[0] != 8 || len > ETH_MTU - IP_HDR) return;   /* echo request only */
  if (net_csum(0, ic, len) != 0) return;
  memmove(out, ic, len);
  out[0] = 0;                                   /* echo reply */
  put16(out + 2, 0);
  put16(out + 2, net_csum(0, out, len));
  ip_send(src, IP_PROTO_ICMP, txbuf, len);
}

/* -------------------------------------------------------------- UDP */
#define UDP_BINDS 4
static struct { uint16_t port; udp_handler h; } udp_tab[UDP_BINDS];

void udp_bind(uint16_t port, udp_handler h)
{
  int i;
  for (i = 0; i < UDP_BINDS; i++)
    if (udp_tab[i].port == port || udp_tab[i].port == 0) {
      udp_tab[i].port = h ? port : 0;
      udp_tab[i].h = h;
      return;
    }
}

static uint32_t pseudo_sum(ip4_t src, ip4_t dst, uint8_t proto, unsigned len)
{
  uint8_t ph[12];
  put32(ph, src); put32(ph + 4, dst);
  ph[8] = 0; ph[9] = proto; put16(ph + 10, (uint16_t)len);
  return net_csum_add(0, ph, 12);
}

int udp_send(ip4_t dst, uint16_t sport, uint16_t dport, uint8_t *frame, unsigned len)
{
  uint8_t *u = frame + ETH_HDR + IP_HDR;
  ip4_t src = net.up ? net.ip : 0;
  uint16_t c;
  put16(u, sport); put16(u + 2, dport);
  put16(u + 4, (uint16_t)(UDP_HDR + len));
  put16(u + 6, 0);
  c = net_csum(pseudo_sum(src, dst, IP_PROTO_UDP, UDP_HDR + len), u, UDP_HDR + len);
  put16(u + 6, c ? c : 0xffff);
  if (dst == 0xffffffffUL && !net.up)
    return ip_send_bcast(IP_PROTO_UDP, frame, UDP_HDR + len, src);
  if (dst == 0xffffffffUL)
    return ip_send_bcast(IP_PROTO_UDP, frame, UDP_HDR + len, src);
  return ip_send(dst, IP_PROTO_UDP, frame, UDP_HDR + len);
}

static void udp_input(ip4_t src, ip4_t dst, const uint8_t *u, unsigned len)
{
  uint16_t ulen, dport;
  int i;
  if (len < UDP_HDR) return;
  ulen = get16(u + 4);
  if (ulen < UDP_HDR || ulen > len) return;
  if (get16(u + 6) && net_csum(pseudo_sum(src, dst, IP_PROTO_UDP, ulen), u, ulen) != 0)
    return;
  dport = get16(u + 2);
  for (i = 0; i < UDP_BINDS; i++)
    if (udp_tab[i].port == dport && udp_tab[i].h) {
      udp_tab[i].h(src, get16(u), u + UDP_HDR, ulen - UDP_HDR);
      return;
    }
}

/* ------------------------------------------------------------ input */
static void ip_input(const uint8_t *eth, const uint8_t *ip, unsigned len)
{
  unsigned hl, tl;
  ip4_t src, dst;
  if (len < IP_HDR || (ip[0] >> 4) != 4) return;
  hl = (ip[0] & 15) * 4;
  tl = get16(ip + 2);
  if (hl < IP_HDR || tl < hl || tl > len) return;
  if (net_csum(0, ip, hl) != 0) return;
  if ((get16(ip + 6) & 0x3fff) != 0) { net.rx_dropped++; return; }   /* fragments */
  src = get32(ip + 12);
  dst = get32(ip + 16);

  if (!net.up) {                          /* only DHCP replies before an address */
    if (ip[9] == IP_PROTO_UDP) udp_input(src, dst, ip + hl, tl - hl);
    return;
  }
  if (dst != net.ip && dst != 0xffffffffUL && dst != (net.ip | ~net.mask)) return;
  /* learn the sender's MAC (saves an ARP round trip for the replies) */
  if (((src ^ net.ip) & net.mask) == 0 && src != net.ip) {
    struct arp_entry *e = arp_find(src);
    if (!e || e->valid != 1 || memcmp(e->mac, eth + 6, 6)) arp_learn(src, eth + 6);
    else e->stamp = sys_ms();
  }
  switch (ip[9]) {
  case IP_PROTO_ICMP: if (dst == net.ip) icmp_input(src, ip + hl, tl - hl); break;
  case IP_PROTO_UDP:  udp_input(src, dst, ip + hl, tl - hl); break;
  case IP_PROTO_TCP:  if (dst == net.ip) tcp_input(src, ip + hl, tl - hl); break;
  }
}

int net_input(uint8_t *f, unsigned len)
{
  uint16_t type;
  if (len < ETH_HDR) return 0;
  if (memcmp(f, net.cfg.mac, 6) && memcmp(f, bcast_mac, 6)) return 0;
  net.rx_frames++;
  type = get16(f + 12);
  if (type == ETHTYPE_ARP) arp_input(f + ETH_HDR, len - ETH_HDR);
  else if (type == ETHTYPE_IP) ip_input(f, f + ETH_HDR, len - ETH_HDR);
  return 1;
}

void net_poll(void)
{
  int n = nic_recv(rxbuf, sizeof(rxbuf));
  if (n > 0) net_input(rxbuf, (unsigned)n);
}

void net_init(const struct net_config *cfg)
{
  memset(&net, 0, sizeof(net));
  memset(arp_tab, 0, sizeof(arp_tab));
  net.cfg = *cfg;
  ip_ident = (uint16_t)sys_ms();
  tcp_init();
  if (cfg->dhcp) {
    dhcp_start();
  } else {
    net.ip = cfg->ip; net.mask = cfg->mask; net.gw = cfg->gw;
    net.up = 1;
    /* gratuitous ARP: announce our address */
    arp_send(1, bcast_mac, net.ip, (const uint8_t *)"\0\0\0\0\0\0");
  }
}

void net_timers(void)
{
  dhcp_timers();
  tcp_timers();
}
