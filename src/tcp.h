/*
 * XNETFTP - TCP (RFC 793, RFC 1122, RFC 6298 timers, RFC 5681 fast
 * retransmit).  Passive open only (servers), static buffers.
 *
 * Copyright (c) 2026 Haltero / Abstract.  MIT licence, see LICENSE.
 */
#ifndef XNETFTP_TCP_H
#define XNETFTP_TCP_H

#include "net.h"

typedef struct tcp_conn tcp_conn;

/* Callbacks of the application that owns a connection. */
struct tcp_cb {
  /* in-order data from the peer: the application takes all of it */
  void (*recv)(tcp_conn *c, const uint8_t *data, unsigned len);
  /* the peer acknowledged data: there is room to send more */
  void (*sent)(tcp_conn *c);
  /* the peer closed its side (FIN): no more data will come */
  void (*peer_closed)(tcp_conn *c);
  /* the connection is gone (closed, reset or timed out): forget c */
  void (*closed)(tcp_conn *c, int error);
};

enum tcp_state {
  TCP_CLOSED = 0, TCP_SYN_RCVD, TCP_ESTABLISHED, TCP_FIN_WAIT_1,
  TCP_FIN_WAIT_2, TCP_CLOSING, TCP_TIME_WAIT, TCP_CLOSE_WAIT, TCP_LAST_ACK
};

struct tcp_conn {
  uint8_t  state;
  uint8_t  big;              /* uses a large send buffer            */
  uint8_t  fin_wanted;       /* application asked to close          */
  uint8_t  fin_sent;
  uint8_t  dupacks;
  uint8_t  retries;
  uint8_t  timing;           /* an RTT measurement is running       */
  uint8_t  probe;            /* send a zero-window probe            */
  ip4_t    rip;
  uint16_t rport, lport;
  uint32_t snd_una, snd_nxt, snd_max;
  uint32_t rcv_nxt;
  uint32_t snd_wnd;          /* peer's window                       */
  uint16_t mss;              /* peer's MSS                          */
  uint16_t rcv_wnd;          /* window we advertise                 */
  /* send ring: bytes from snd_una not yet acknowledged + unsent    */
  uint8_t *sbuf;
  uint16_t scap, shead, slen;
  /* retransmission timer */
  uint32_t rto_at;           /* deadline (valid when rto_on)        */
  uint8_t  rto_on;
  uint16_t rto;              /* current timeout, ms                 */
  int32_t  srtt, rttvar;     /* scaled by 8 and 4 (RFC 6298)        */
  uint32_t rtt_seq, rtt_start;
  uint32_t tw_until;         /* TIME_WAIT end                       */
  const struct tcp_cb *cb;   /* NULL when nobody owns it            */
  void    *app;
  struct tcp_listener *from; /* listener that accepted it           */
};

/* A listening port.  accept() is called when a connection is
 * established; it sets c->cb / c->app and returns 1, or returns 0 to
 * refuse it (the connection is reset). */
typedef int (*tcp_accept_fn)(tcp_conn *c, void *arg);
struct tcp_listener {
  uint16_t port;
  uint8_t  big;              /* connections get a large send buffer */
  uint8_t  oneshot;          /* stop listening after one connection */
  ip4_t    only_from;        /* 0: anyone, else this address only   */
  tcp_accept_fn accept;
  void    *arg;
};

void tcp_init(void);
void tcp_input(ip4_t src, const uint8_t *seg, unsigned len);
void tcp_timers(void);

struct tcp_listener *tcp_listen(uint16_t port, int big, int oneshot, ip4_t only_from,
                                tcp_accept_fn fn, void *arg);
void tcp_unlisten(struct tcp_listener *l);

/* queue data; returns the number of bytes taken (may be less) */
unsigned tcp_write(tcp_conn *c, const void *data, unsigned len);
unsigned tcp_space(const tcp_conn *c);
unsigned tcp_unacked(const tcp_conn *c);   /* bytes queued, not yet acked */
void tcp_flush(tcp_conn *c);               /* send what the window allows */
void tcp_close(tcp_conn *c);               /* graceful: FIN after the data */
void tcp_abort(tcp_conn *c);               /* RST now; no closed() call    */
int  tcp_conns_in_use(void);

#endif
