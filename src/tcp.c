/*
 * XNETFTP - TCP.
 *
 * Copyright (c) 2026 Haltero / Abstract.  MIT licence, see LICENSE.
 *
 * Written from RFC 793 (state machine), RFC 1122 (host requirements),
 * RFC 6298 (retransmission timer) and RFC 5681 (fast retransmit).
 * Simplifications, fine on a LAN: passive open only, out-of-order
 * segments are dropped (the peer retransmits), go-back-N retransmission,
 * no window scaling, no SACK, no Nagle, an ACK for every data segment.
 */
#include <string.h>
#include "tcp.h"
#ifdef XNETFTP_DEBUG
#define DBG(...) sys_log(__VA_ARGS__)
#else
#define DBG(...) do {} while (0)
#endif

#define F_FIN 0x01
#define F_SYN 0x02
#define F_RST 0x04
#define F_PSH 0x08
#define F_ACK 0x10

#define SEQ_LT(a,b)  ((int32_t)((a) - (b)) < 0)
#define SEQ_LE(a,b)  ((int32_t)((a) - (b)) <= 0)
#define SEQ_GT(a,b)  ((int32_t)((a) - (b)) > 0)
#define SEQ_GE(a,b)  ((int32_t)((a) - (b)) >= 0)

#define RTO_INIT     1000
#define RTO_MIN      250
#define RTO_MAX      16000
#define MAX_RETRIES  8
#define TIME_WAIT_MS 2000
#define FIN_WAIT_2_MS 30000

/* receive windows we advertise.  The NetUSBee's receive ring holds a
 * few full frames (nic_rx_frames()): a larger window would only
 * overflow it. */
#define WND_SMALL    2048
static uint16_t wnd_big = 3 * TCP_MSS;

/* out-of-order segments kept for the large (data) connections, so that
 * one lost segment does not cost the ones that follow it */
#define OOO_SLOTS    2
struct ooo_seg { uint8_t used; uint32_t seq; uint16_t len; uint8_t data[TCP_MSS]; };
static struct ooo_seg ooo[TCP_CONNS][OOO_SLOTS];

/* static send buffers: everything belongs to the program (an accessory
 * must not Malloc() memory at run time) */
#define BIG_BUFS     6
#define BIG_SIZE     (8 * TCP_MSS)
#define SMALL_BUFS   (TCP_CONNS - BIG_BUFS)
#define SMALL_SIZE   1024

static tcp_conn conns[TCP_CONNS];
static struct tcp_listener listeners[TCP_LISTENERS];
static uint8_t big_mem[BIG_BUFS][BIG_SIZE];
static uint8_t small_mem[SMALL_BUFS][SMALL_SIZE];
static uint8_t big_used[BIG_BUFS], small_used[SMALL_BUFS];
static uint32_t iss_seed;

/* ------------------------------------------------------------ helpers */
static uint32_t pseudo(ip4_t src, ip4_t dst, unsigned len)
{
  uint8_t ph[12];
  put32(ph, src); put32(ph + 4, dst);
  ph[8] = 0; ph[9] = IP_PROTO_TCP; put16(ph + 10, (uint16_t)len);
  return net_csum_add(0, ph, 12);
}

static int get_buffer(tcp_conn *c, int big)
{
  int i;
  if (!big)
    for (i = 0; i < SMALL_BUFS; i++)
      if (!small_used[i]) { small_used[i] = 1; c->sbuf = small_mem[i]; c->scap = SMALL_SIZE; c->big = 0; return 1; }
  for (i = 0; i < BIG_BUFS; i++)           /* a small one may borrow a large */
    if (!big_used[i]) { big_used[i] = 1; c->sbuf = big_mem[i]; c->scap = BIG_SIZE; c->big = 1; return 1; }
  return 0;
}

/* Give the send buffer back as soon as everything is acknowledged.  A
 * client that fetches many files opens one connection per file: the
 * closing ones must not keep the buffers the next files need. */
static void release_buffer(tcp_conn *c)
{
  int i;
  if (!c->sbuf) return;
  for (i = 0; i < BIG_BUFS; i++)   if (c->sbuf == big_mem[i])   big_used[i] = 0;
  for (i = 0; i < SMALL_BUFS; i++) if (c->sbuf == small_mem[i]) small_used[i] = 0;
  c->sbuf = NULL;
  c->slen = 0;
}

static void conn_free(tcp_conn *c)
{
  memset(ooo[c - conns], 0, sizeof(ooo[0]));
  release_buffer(c);
  memset(c, 0, sizeof(*c));
}

/* tell the owner the connection is gone, then detach it */
static void notify_closed(tcp_conn *c, int error)
{
  const struct tcp_cb *cb = c->cb;
  c->cb = NULL;
  if (cb && cb->closed) cb->closed(c, error);
}

static void arm_rto(tcp_conn *c)
{
  c->rto_on = 1;
  c->rto_at = sys_ms() + c->rto;
}

/* build and send one segment; data comes from the send ring at offset
 * 'off' from snd_una */
static void send_seg(tcp_conn *c, uint8_t flags, uint32_t seq, unsigned off, unsigned len)
{
  uint8_t *f = net_txbuf();
  uint8_t *t = f + ETH_HDR + IP_HDR;
  unsigned hl = TCP_HDR, total;
  put16(t, c->lport);
  put16(t + 2, c->rport);
  put32(t + 4, seq);
  put32(t + 8, (flags & F_ACK) ? c->rcv_nxt : 0);
  if (flags & F_SYN) {                    /* MSS option */
    t[20] = 2; t[21] = 4; put16(t + 22, TCP_MSS);
    hl += 4;
  }
  t[12] = (uint8_t)((hl / 4) << 4);
  t[13] = flags;
  put16(t + 14, c->rcv_wnd);
  put16(t + 16, 0);
  put16(t + 18, 0);
  if (len) {
    unsigned pos = (c->shead + off) % c->scap;
    unsigned first = c->scap - pos;
    if (first > len) first = len;
    memcpy(t + hl, c->sbuf + pos, first);
    if (first < len) memcpy(t + hl + first, c->sbuf, len - first);
  }
  total = hl + len;
  put16(t + 16, net_csum(pseudo(net.ip, c->rip, total), t, total));
  ip_send(c->rip, IP_PROTO_TCP, f, total);
}

static void send_ack(tcp_conn *c) { send_seg(c, F_ACK, c->snd_nxt, 0, 0); }

/* RST for a segment that belongs to no connection (RFC 793 p.36) */
static void send_reset(ip4_t src, const uint8_t *seg, unsigned dlen)
{
  tcp_conn tmp;
  uint8_t flags = seg[13];
  memset(&tmp, 0, sizeof(tmp));
  tmp.rip = src; tmp.rport = get16(seg); tmp.lport = get16(seg + 2);
  if (flags & F_RST) return;
  if (flags & F_ACK) {
    send_seg(&tmp, F_RST, get32(seg + 8), 0, 0);
  } else {
    tmp.rcv_nxt = get32(seg + 4) + dlen + ((flags & F_SYN) ? 1 : 0) + ((flags & F_FIN) ? 1 : 0);
    send_seg(&tmp, F_RST | F_ACK, 0, 0, 0);
  }
}

/* ------------------------------------------------------------- output */
static int can_send(const tcp_conn *c)
{
  return c->state == TCP_ESTABLISHED || c->state == TCP_CLOSE_WAIT ||
         c->state == TCP_FIN_WAIT_1 || c->state == TCP_LAST_ACK || c->state == TCP_CLOSING;
}

static void tcp_output(tcp_conn *c)
{
  uint32_t wnd = c->snd_wnd;
  if (!can_send(c)) return;
  if (wnd == 0 && c->probe) wnd = 1;          /* zero-window probe */
  c->probe = 0;
  for (;;) {
    uint32_t off = c->snd_nxt - c->snd_una;    /* already sent, unacked */
    if (off < c->slen) {
      uint32_t n = c->slen - off;
      uint8_t flags = F_ACK;
      if (off >= wnd) break;
      if (n > wnd - off) n = wnd - off;
      if (n > c->mss) n = c->mss;
      if (off + n == c->slen) flags |= F_PSH;
      send_seg(c, flags, c->snd_nxt, off, n);
      c->snd_nxt += n;
      if (SEQ_GT(c->snd_nxt, c->snd_max)) {
        if (!c->timing) { c->timing = 1; c->rtt_seq = c->snd_nxt; c->rtt_start = sys_ms(); }
        c->snd_max = c->snd_nxt;
      }
      if (!c->rto_on) arm_rto(c);
    } else if (c->fin_wanted && off == c->slen) {
      send_seg(c, F_FIN | F_ACK, c->snd_nxt, 0, 0);
      c->snd_nxt++;
      if (SEQ_GT(c->snd_nxt, c->snd_max)) c->snd_max = c->snd_nxt;
      c->fin_sent = 1;
      if (c->state == TCP_ESTABLISHED) c->state = TCP_FIN_WAIT_1;
      else if (c->state == TCP_CLOSE_WAIT) c->state = TCP_LAST_ACK;
      if (!c->rto_on) arm_rto(c);
      break;
    } else
      break;
  }
  /* nothing in flight but data waits for a window: probe it later */
  if (c->snd_wnd == 0 && c->slen && c->snd_una == c->snd_max && !c->rto_on) arm_rto(c);
}

/* -------------------------------------------------------------- public */
void tcp_init(void)
{
  int i;
  for (i = 0; i < TCP_CONNS; i++) memset(&conns[i], 0, sizeof(conns[i]));
  memset(listeners, 0, sizeof(listeners));
  memset(big_used, 0, sizeof(big_used));
  memset(small_used, 0, sizeof(small_used));
  iss_seed = sys_ms() * 2654435761UL;
  memset(ooo, 0, sizeof(ooo));
  {
    unsigned f = nic_rx_frames();          /* full frames the card can hold */
    if (f > 7) f = 7;
    if (f < 3) f = 3;
    wnd_big = (uint16_t)((f - 1) * TCP_MSS);
  }
}

struct tcp_listener *tcp_listen(uint16_t port, int big, int oneshot, ip4_t only_from,
                                tcp_accept_fn fn, void *arg)
{
  int i;
  for (i = 0; i < TCP_LISTENERS; i++)
    if (listeners[i].port == 0) {
      listeners[i].port = port; listeners[i].big = (uint8_t)big;
      listeners[i].oneshot = (uint8_t)oneshot; listeners[i].only_from = only_from;
      listeners[i].accept = fn; listeners[i].arg = arg;
      return &listeners[i];
    }
  return NULL;
}

void tcp_unlisten(struct tcp_listener *l)
{
  int i;
  if (!l) return;
  for (i = 0; i < TCP_CONNS; i++) if (conns[i].from == l) conns[i].from = NULL;
  memset(l, 0, sizeof(*l));
}

unsigned tcp_space(const tcp_conn *c)
{
  if (c->state != TCP_ESTABLISHED && c->state != TCP_CLOSE_WAIT) return 0;
  if (c->fin_wanted) return 0;
  return (unsigned)(c->scap - c->slen);
}

unsigned tcp_unacked(const tcp_conn *c) { return c->slen; }

unsigned tcp_write(tcp_conn *c, const void *data, unsigned len)
{
  const uint8_t *d = data;
  unsigned room = tcp_space(c), done = 0;
  if (len > room) len = room;
  while (done < len) {
    unsigned pos = (unsigned)((c->shead + c->slen) % c->scap);
    unsigned n = c->scap - pos;
    if (n > len - done) n = len - done;
    memcpy(c->sbuf + pos, d + done, n);
    c->slen = (uint16_t)(c->slen + n);
    done += n;
  }
  if (done) tcp_output(c);
  return done;
}

void tcp_flush(tcp_conn *c) { tcp_output(c); }

void tcp_close(tcp_conn *c)
{
  if (c->state == TCP_SYN_RCVD) { tcp_abort(c); return; }
  if (c->fin_wanted || !can_send(c)) return;
  c->fin_wanted = 1;
  tcp_output(c);
}

void tcp_abort(tcp_conn *c)
{
  if (c->state != TCP_CLOSED && c->state != TCP_TIME_WAIT)
    send_seg(c, F_RST | F_ACK, c->snd_nxt, 0, 0);
  conn_free(c);
}

int tcp_conns_in_use(void)
{
  int i, n = 0;
  for (i = 0; i < TCP_CONNS; i++) if (conns[i].state != TCP_CLOSED) n++;
  return n;
}

/* --------------------------------------------------------------- input */
static void rtt_sample(tcp_conn *c, uint32_t m)
{
  int32_t delta;
  if (c->srtt == 0) {
    c->srtt = (int32_t)m << 3;
    c->rttvar = (int32_t)m << 1;
  } else {
    delta = (int32_t)m - (c->srtt >> 3);
    c->srtt += delta;
    if (delta < 0) delta = -delta;
    c->rttvar += delta - (c->rttvar >> 2);
  }
  m = (uint32_t)((c->srtt >> 3) + (c->rttvar > 40 ? c->rttvar : 40));
  if (m < RTO_MIN) m = RTO_MIN;
  if (m > RTO_MAX) m = RTO_MAX;
  c->rto = (uint16_t)m;
}

/* process the ACK field; returns 0 if the connection is gone */
static int do_ack(tcp_conn *c, uint32_t ack, uint32_t wnd, unsigned dlen, uint8_t flags)
{
  if (SEQ_GT(ack, c->snd_max)) { send_ack(c); return 1; }   /* acks unsent data */
  if (SEQ_GT(ack, c->snd_una)) {
    uint32_t acked = ack - c->snd_una;
    uint32_t data = acked > c->slen ? c->slen : acked;
    int fin_acked = c->fin_sent && ack == c->snd_max && acked > data;
    c->shead = (uint16_t)((c->shead + data) % c->scap);
    c->slen = (uint16_t)(c->slen - data);
    c->snd_una = ack;
    if (SEQ_LT(c->snd_nxt, c->snd_una)) c->snd_nxt = c->snd_una;
    c->retries = 0; c->dupacks = 0;
    if (c->timing && SEQ_GE(ack, c->rtt_seq)) { c->timing = 0; rtt_sample(c, sys_ms() - c->rtt_start); }
    c->snd_wnd = wnd;
    if (c->snd_una == c->snd_max) c->rto_on = 0; else arm_rto(c);
    if (data && c->cb && c->cb->sent) {
      c->cb->sent(c);
      if (c->state == TCP_CLOSED) return 0;
    }
    if (fin_acked) {
      if (c->state == TCP_FIN_WAIT_1) {
        c->state = TCP_FIN_WAIT_2;
        release_buffer(c);
        c->tw_until = sys_ms() + FIN_WAIT_2_MS;
      } else if (c->state == TCP_CLOSING) {
        c->state = TCP_TIME_WAIT; c->tw_until = sys_ms() + TIME_WAIT_MS;
        release_buffer(c);
        notify_closed(c, 0);
        return 1;
      } else if (c->state == TCP_LAST_ACK) {
        notify_closed(c, 0);
        conn_free(c);
        return 0;
      }
    }
  } else if (ack == c->snd_una) {
    if (dlen == 0 && !(flags & (F_SYN | F_FIN)) && wnd == c->snd_wnd && c->snd_una != c->snd_max) {
      if (++c->dupacks == 3) {           /* fast retransmit */
        c->snd_nxt = c->snd_una;
        c->timing = 0;
      }
    } else if (wnd != c->snd_wnd)
      c->dupacks = 0;
    c->snd_wnd = wnd;                     /* window update */
  }
  return 1;
}

/* the oldest TIME_WAIT connection, freed for reuse (TIME_WAIT only
 * protects against late duplicates; a new connection is worth more) */
static tcp_conn *reclaim_time_wait(void)
{
  tcp_conn *best = NULL;
  int i;
  for (i = 0; i < TCP_CONNS; i++)
    if (conns[i].state == TCP_TIME_WAIT &&
        (!best || (int32_t)(conns[i].tw_until - best->tw_until) < 0))
      best = &conns[i];
  if (best) conn_free(best);
  return best;
}

static tcp_conn *find_conn(ip4_t src, uint16_t sport, uint16_t dport)
{
  int i;
  for (i = 0; i < TCP_CONNS; i++)
    if (conns[i].state != TCP_CLOSED && conns[i].rip == src &&
        conns[i].rport == sport && conns[i].lport == dport)
      return &conns[i];
  return NULL;
}

static void new_conn(ip4_t src, const uint8_t *seg, unsigned hl)
{
  struct tcp_listener *l = NULL;
  tcp_conn *c = NULL;
  uint16_t dport = get16(seg + 2);
  unsigned i;
  for (i = 0; i < TCP_LISTENERS; i++)
    if (listeners[i].port == dport) { l = &listeners[i]; break; }
  if (!l || (l->only_from && l->only_from != src)) { DBG("rst: no listener port %u", dport); send_reset(src, seg, 0); return; }
  for (i = 0; i < TCP_CONNS; i++)
    if (conns[i].state == TCP_CLOSED) { c = &conns[i]; break; }
  if (!c) c = reclaim_time_wait();
  if (c) {
    /* no buffer free: TIME_WAIT connections hold them */
    while (!get_buffer(c, l->big))
      if (!reclaim_time_wait()) { c = NULL; break; }
  }
  if (!c) { DBG("rst: no slot/buffer port %u", dport); send_reset(src, seg, 0); return; }

  c->state = TCP_SYN_RCVD;
  c->rip = src; c->rport = get16(seg); c->lport = dport;
  c->rcv_nxt = get32(seg + 4) + 1;
  iss_seed = iss_seed * 1103515245UL + 12345 + sys_ms();
  c->snd_una = iss_seed;
  c->snd_nxt = c->snd_max = iss_seed + 1;
  c->snd_wnd = get16(seg + 14);
  c->mss = 536;
  for (i = TCP_HDR; i + 1 < hl; ) {      /* options: look for the MSS */
    uint8_t kind = seg[i];
    if (kind == 0) break;
    if (kind == 1) { i++; continue; }
    if (seg[i + 1] < 2) break;
    if (kind == 2 && seg[i + 1] == 4 && i + 4 <= hl) c->mss = get16(seg + i + 2);
    i += seg[i + 1];
  }
  if (c->mss > TCP_MSS) c->mss = TCP_MSS;
  if (c->mss < 64) c->mss = 64;
  c->rcv_wnd = c->big ? wnd_big : WND_SMALL;
  c->rto = RTO_INIT;
  c->from = l;
  send_seg(c, F_SYN | F_ACK, c->snd_una, 0, 0);
  arm_rto(c);
}

void tcp_input(ip4_t src, const uint8_t *seg, unsigned len)
{
  tcp_conn *c;
  unsigned hl, dlen;
  uint8_t flags;
  uint32_t seq, ack, wnd;
  const uint8_t *data;

  if (len < TCP_HDR) return;
  if (net_csum(pseudo(src, net.ip, len), seg, len) != 0) return;
  hl = (seg[12] >> 4) * 4;
  if (hl < TCP_HDR || hl > len) return;
  flags = seg[13];
  seq = get32(seg + 4);
  ack = get32(seg + 8);
  wnd = get16(seg + 14);
  data = seg + hl;
  dlen = len - hl;

  c = find_conn(src, get16(seg), get16(seg + 2));

  if (c && c->state == TCP_TIME_WAIT && (flags & F_SYN) && !(flags & F_ACK)) {
    conn_free(c);                         /* new incarnation of the pair */
    c = NULL;
  }
  if (!c) {
    if ((flags & (F_SYN | F_ACK | F_RST)) == F_SYN) new_conn(src, seg, hl);
    else send_reset(src, seg, dlen);
    return;
  }

  if (flags & F_RST) {
    /* accept a reset whose sequence number is in the window */
    if (c->state == TCP_SYN_RCVD || (SEQ_GE(seq, c->rcv_nxt) && SEQ_LT(seq, c->rcv_nxt + c->rcv_wnd + 1))) {
      if (c->state != TCP_TIME_WAIT) notify_closed(c, 1);
      conn_free(c);
    }
    return;
  }

  if (c->state == TCP_SYN_RCVD) {
    if (flags & F_SYN) {                  /* our SYN-ACK was lost */
      if (seq + 1 == c->rcv_nxt) send_seg(c, F_SYN | F_ACK, c->snd_una, 0, 0);
      return;
    }
    if (!(flags & F_ACK) || ack != c->snd_una + 1) { send_reset(src, seg, dlen); return; }
    c->snd_una = ack;
    c->snd_wnd = wnd;
    c->rto_on = 0; c->retries = 0;
    c->state = TCP_ESTABLISHED;
    {
      struct tcp_listener *l = c->from;
      if (!l || !l->accept || !l->accept(c, l->arg)) { tcp_abort(c); return; }
      if (c->state == TCP_CLOSED) return;
      if (l->oneshot) tcp_unlisten(l);
    }
    /* the same segment may carry data: go on */
  } else if (flags & F_SYN) {
    send_ack(c);                          /* duplicate SYN */
    return;
  }

  if (!(flags & F_ACK)) return;
  if (!do_ack(c, ack, wnd, dlen, flags)) return;
  if (c->state == TCP_CLOSED) return;

  /* ---- data and FIN */
  if (dlen || (flags & F_FIN)) {
    int in_order = 0;
    if (seq == c->rcv_nxt) in_order = 1;
    else if (SEQ_LT(seq, c->rcv_nxt) && SEQ_GT(seq + dlen, c->rcv_nxt)) {
      unsigned skip = c->rcv_nxt - seq;   /* partly old: keep the new part */
      data += skip; dlen -= skip; in_order = 1;
    }
    if (!in_order) {
      /* ahead of what we expect: keep it if it fits in the window */
      if (c->big && dlen && dlen <= TCP_MSS && SEQ_GT(seq, c->rcv_nxt) &&
          SEQ_LE(seq + dlen, c->rcv_nxt + c->rcv_wnd) && c->state != TCP_CLOSE_WAIT) {
        struct ooo_seg *q = ooo[c - conns];
        int k, slot = -1;
        for (k = 0; k < OOO_SLOTS; k++)
          if (q[k].used && q[k].seq == seq) slot = -2;     /* have it */
        for (k = 0; k < OOO_SLOTS && slot == -1; k++)
          if (!q[k].used) slot = k;
        if (slot >= 0) {
          q[slot].used = 1; q[slot].seq = seq; q[slot].len = (uint16_t)dlen;
          memcpy(q[slot].data, data, dlen);
        }
      }
      send_ack(c); tcp_output(c); return;
    }

    if (dlen && (c->state == TCP_ESTABLISHED || c->state == TCP_FIN_WAIT_1 ||
                 c->state == TCP_FIN_WAIT_2)) {
      c->rcv_nxt += dlen;
      if (c->cb && c->cb->recv) {
        c->cb->recv(c, data, dlen);
        if (c->state == TCP_CLOSED) return;
      }
      /* the gap may be filled: deliver the segments kept aside */
      if (c->big) {
        struct ooo_seg *q = ooo[c - conns];
        int k, again = 1;
        while (again) {
          again = 0;
          for (k = 0; k < OOO_SLOTS; k++) {
            if (!q[k].used) continue;
            if (SEQ_LE(q[k].seq + q[k].len, c->rcv_nxt)) { q[k].used = 0; continue; }
            if (SEQ_LE(q[k].seq, c->rcv_nxt)) {
              unsigned skip = c->rcv_nxt - q[k].seq;
              unsigned n = q[k].len - skip;
              q[k].used = 0;
              c->rcv_nxt += n;
              if (c->cb && c->cb->recv) {
                c->cb->recv(c, q[k].data + skip, n);
                if (c->state == TCP_CLOSED) return;
              }
              again = 1;
            }
          }
        }
      }
    }
    if (flags & F_FIN) {
      c->rcv_nxt++;
      switch (c->state) {
      case TCP_ESTABLISHED:
        c->state = TCP_CLOSE_WAIT;
        send_ack(c);
        if (c->cb && c->cb->peer_closed) c->cb->peer_closed(c);
        if (c->state == TCP_CLOSED) return;
        tcp_output(c);
        return;
      case TCP_FIN_WAIT_1:
        c->state = TCP_CLOSING;
        break;
      case TCP_FIN_WAIT_2:
        c->state = TCP_TIME_WAIT;
        c->tw_until = sys_ms() + TIME_WAIT_MS;
        send_ack(c);
        if (c->cb && c->cb->peer_closed) c->cb->peer_closed(c);
        notify_closed(c, 0);
        return;
      default:
        break;                             /* retransmitted FIN: re-ack */
      }
    }
    send_ack(c);
  }
  tcp_output(c);
}

/* -------------------------------------------------------------- timers */
void tcp_timers(void)
{
  uint32_t now = sys_ms();
  int i;
  for (i = 0; i < TCP_CONNS; i++) {
    tcp_conn *c = &conns[i];
    if (c->state == TCP_CLOSED) continue;
    if (c->state == TCP_TIME_WAIT) {
      if ((int32_t)(now - c->tw_until) >= 0) conn_free(c);
      continue;
    }
    if (c->state == TCP_FIN_WAIT_2 && (int32_t)(now - c->tw_until) >= 0) {
      notify_closed(c, 0);                 /* the peer never closed */
      conn_free(c);
      continue;
    }
    if (!c->rto_on || (int32_t)(now - c->rto_at) < 0) continue;
    c->rto_on = 0;
    if (c->snd_una == c->snd_max && c->state != TCP_SYN_RCVD) {
      /* nothing unacknowledged: a zero-window probe */
      if (c->slen && c->snd_wnd == 0) { c->probe = 1; tcp_output(c); arm_rto(c); }
      continue;
    }
    if (++c->retries > MAX_RETRIES) {
      send_seg(c, F_RST | F_ACK, c->snd_nxt, 0, 0);
      notify_closed(c, 1);
      conn_free(c);
      continue;
    }
    c->rto = (uint16_t)(c->rto * 2 > RTO_MAX ? RTO_MAX : c->rto * 2);
    c->timing = 0;                         /* Karn: no RTT from a retransmission */
    if (c->state == TCP_SYN_RCVD) {
      send_seg(c, F_SYN | F_ACK, c->snd_una, 0, 0);
      arm_rto(c);
      continue;
    }
    c->snd_nxt = c->snd_una;               /* go back N */
    if (c->snd_wnd == 0) c->probe = 1;
    tcp_output(c);
    arm_rto(c);
  }
}
