/* XNETFTP - Atari side of the VNC server.  MIT licence, see LICENSE. */
#ifndef XNETFTP_VNC_TOS_H
#define XNETFTP_VNC_TOS_H
void vnc_tos_init(void);          /* user mode, once                     */
long vnc_tos_init_super(void);    /* supervisor mode, once (Supexec)     */
#endif
