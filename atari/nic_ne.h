/* XNETFTP - NetUSBee / EtherNEC driver.  MIT licence, see LICENSE. */
#ifndef XNETFTP_NIC_NE_H
#define XNETFTP_NIC_NE_H
#include <stdint.h>
/* mac: address to use, or zeros to take the card's own (returned).
 * cpu: value of the _CPU cookie.  0 = ok, -1 = no card.  Supervisor. */
int  nic_open(uint8_t *mac, long cpu);
void nic_close(void);
#endif
