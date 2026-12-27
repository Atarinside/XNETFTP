/* XNETFTP - card that never receives, to try the accessory in an emulator. MIT licence. */
#include <string.h>
#include "../src/net.h"
#include "../atari/nic_ne.h"
int nic_open(uint8_t *mac, long cpu) { memcpy(mac, "\2ATARI", 6); return 0; }
void nic_close(void) {}
int nic_send(const uint8_t *f, unsigned len) { return (int)len; }
int nic_recv(uint8_t *f, unsigned max) { return 0; }
unsigned nic_rx_frames(void) { return 4; }
