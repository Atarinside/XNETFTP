/*
 * XNETFTP - FTP server (RFC 959, RFC 2428 EPSV, RFC 3659 SIZE/MDTM/MLSD/REST).
 *
 * Copyright (c) 2026 Haltero / Abstract.  MIT licence, see LICENSE.
 */
#ifndef XNETFTP_FTPD_H
#define XNETFTP_FTPD_H

#include <stdint.h>

#define FTP_SESSIONS 4

struct ftpd_config {
  uint16_t port;          /* control port, 21                         */
  char user[24];          /* empty: any user name / password accepted */
  char pass[24];
  int  floppies;          /* 1: show A: and B: (an empty drive makes  */
                          /*    TOS show its "insert disk" alert)     */
  int  number;            /* 1: a long name whose cut form exists is  */
                          /*    stored as NAME~1, ~2...; 0: replaced  */
  int  reboot;            /* 1: "SITE REBOOT" restarts the computer   */
};

struct ftpd_status {
  int      sessions;      /* connected clients                        */
  int      busy;          /* a transfer is running                    */
  char     what[48];      /* "RETR FILE.TXT"                          */
  uint32_t bytes;         /* bytes of the current / last transfer     */
  uint32_t total;         /* bytes of all the transfers since the start */
  uint32_t files_in, files_out;
};

int  ftpd_start(const struct ftpd_config *cfg);  /* 0 = ok */
void ftpd_stop(void);
void ftpd_account(const struct ftpd_config *cfg);  /* new user, password
                                    (for the logins to come) and "number" */
void ftpd_poll(void);           /* call often: moves file data          */
void ftpd_status(struct ftpd_status *st);
int  ftpd_reboot_due(void);     /* 1: a client asked for a restart and  */
                                /*    its answer has had time to leave  */

#endif
