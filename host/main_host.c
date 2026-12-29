/*
 * XNETFTP - PC test program: the same stack and FTP server, on a Linux
 * TAP interface instead of the NetUSBee.
 *
 *   xnetftp_host [-i tap0] [-a 10.99.0.2] [-d] [-l LOSS%] [-u user -p pass]
 *
 * -s makes the card as slow as on an Atari (2500 us per KB is about right).
 * -l drops that percentage of frames in each direction, to test the
 * TCP retransmissions.
 *
 * Copyright (c) 2026 Haltero / Abstract.  MIT licence, see LICENSE.
 */
#define _DEFAULT_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <fcntl.h>
#include <unistd.h>
#include <poll.h>
#include <time.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <linux/if.h>
#include <linux/if_tun.h>
#include "../src/net.h"
#include "../src/tcp.h"
#include "../src/ftpd.h"
#include "../src/rfb.h"

void fb_fake_init(int planes, const char *event_file);
void fb_fake_note(const char *what);

static int tap = -1;
static int loss;
static int slow;                 /* -s: time per KB on the card, in us */
static volatile int stop;

uint32_t sys_ms(void)
{
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (uint32_t)(t.tv_sec * 1000 + t.tv_nsec / 1000000);
}

void sys_log(const char *fmt, ...)
{
  va_list ap;
  va_start(ap, fmt);
  fputs("[xnetftp] ", stderr);
  vfprintf(stderr, fmt, ap);
  fputc('\n', stderr);
  va_end(ap);
}

static int lose(void) { return loss && (rand() % 100) < loss; }

int nic_send(const uint8_t *f, unsigned len)
{
  if (slow) usleep(slow * (len + 100) / 1024);
  if (lose()) return 0;
  return (int)write(tap, f, len);
}

int nic_recv(uint8_t *f, unsigned max)
{
  int n = (int)read(tap, f, max);
  if (n > 0 && slow) usleep(slow * (unsigned)(n + 100) / 1024);
  if (n > 0 && lose()) return 0;
  return n > 0 ? n : 0;
}

/* behave like a NetUSBee with the smallest ring (8 KB card memory) */
unsigned nic_rx_frames(void) { return 4; }

static ip4_t parse_ip(const char *s)
{
  unsigned a, b, c, d;
  if (sscanf(s, "%u.%u.%u.%u", &a, &b, &c, &d) != 4) return 0;
  return IP4(a, b, c, d);
}

static void on_sig(int s) { (void)s; stop = 1; }

int main(int argc, char **argv)
{
  struct net_config nc;
  struct ftpd_config fc;
  struct ifreq ifr;
  const char *ifname = "tap0";
  int i, vnc = 0;
  const char *events = NULL;

  memset(&nc, 0, sizeof(nc));
  memset(&fc, 0, sizeof(fc));
  memcpy(nc.mac, "\x02\x00\xA7\xFA\x1C\x01", 6);
  nc.ip = IP4(10, 99, 0, 2); nc.mask = IP4(255, 255, 255, 0); nc.gw = IP4(10, 99, 0, 1);
  strcpy(nc.hostname, "falcon");
  fc.port = 21;
  for (i = 1; i < argc; i++) {
    if (!strcmp(argv[i], "-i") && i + 1 < argc) ifname = argv[++i];
    else if (!strcmp(argv[i], "-a") && i + 1 < argc) nc.ip = parse_ip(argv[++i]);
    else if (!strcmp(argv[i], "-d")) nc.dhcp = 1;
    else if (!strcmp(argv[i], "-l") && i + 1 < argc) loss = atoi(argv[++i]);
    else if (!strcmp(argv[i], "-s") && i + 1 < argc) slow = atoi(argv[++i]);
    else if (!strcmp(argv[i], "-u") && i + 1 < argc) snprintf(fc.user, sizeof(fc.user), "%s", argv[++i]);
    else if (!strcmp(argv[i], "-p") && i + 1 < argc) snprintf(fc.pass, sizeof(fc.pass), "%s", argv[++i]);
    else if (!strcmp(argv[i], "-P") && i + 1 < argc) fc.port = (uint16_t)atoi(argv[++i]);
    else if (!strcmp(argv[i], "-v") && i + 1 < argc) vnc = atoi(argv[++i]);   /* VNC, fake screen of n planes */
    else if (!strcmp(argv[i], "-e") && i + 1 < argc) events = argv[++i];       /* VNC input log */
  }

  tap = open("/dev/net/tun", O_RDWR | O_NONBLOCK);
  if (tap < 0) { perror("tun"); return 1; }
  memset(&ifr, 0, sizeof(ifr));
  ifr.ifr_flags = IFF_TAP | IFF_NO_PI;
  snprintf(ifr.ifr_name, IFNAMSIZ, "%s", ifname);
  if (ioctl(tap, TUNSETIFF, &ifr) < 0) { perror("TUNSETIFF"); return 1; }
  srand((unsigned)sys_ms());
  signal(SIGINT, on_sig); signal(SIGTERM, on_sig);

  net_init(&nc);
  if (ftpd_start(&fc)) { fprintf(stderr, "ftpd_start failed\n"); return 1; }
  sys_log("listening on %s, port %u%s", ifname, fc.port, nc.dhcp ? " (DHCP)" : "");
  if (vnc) { fb_fake_init(vnc, events); if (rfb_start(RFB_PORT)) { fprintf(stderr, "rfb_start failed\n"); return 1; } }

  while (!stop) {
    struct pollfd p = { tap, POLLIN, 0 };
    int k;
    poll(&p, 1, 5);
    for (k = 0; k < 32; k++) {           /* a burst of frames */
      uint8_t f[ETH_FRAME_MAX + 16];
      int n = nic_recv(f, sizeof(f));
      if (n <= 0) break;
      net_input(f, (unsigned)n);
    }
    net_timers();
    ftpd_poll();
    if (vnc) { rfb_poll(); if (rfb_reboot_due()) fb_fake_note("reboot"); }
  }
  if (vnc) rfb_stop();
  ftpd_stop();
  sys_log("rx %lu tx %lu frames", (unsigned long)net.rx_frames, (unsigned long)net.tx_frames);
  return 0;
}
