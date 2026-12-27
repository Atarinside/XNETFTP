/*
 * XNETFTP - file system access used by the FTP server.
 * fs_tos.c: GEMDOS (Atari).  host/fs_posix.c: POSIX, for tests on a PC.
 *
 * Native paths are Atari paths: "C:\FOLDER\FILE.TXT".
 *
 * Copyright (c) 2026 Haltero / Abstract.  MIT licence, see LICENSE.
 */
#ifndef XNETFTP_FS_H
#define XNETFTP_FS_H

#include <stdint.h>

struct fs_entry {
  char     name[64];
  uint32_t size;
  int      isdir;
  int      readonly;
  int      year, mon, day, hour, min, sec;
};

/* directory listing state (big enough for a GEMDOS DTA or a DIR *) */
struct fs_dir {
  long  opaque[16];
  int   first;
  char  path[160];
};

uint32_t fs_drives(void);                      /* bit 0 = A: ... bit 25 = Z: */
int  fs_dir_open(struct fs_dir *d, const char *dir);      /* 0 = ok */
int  fs_dir_next(struct fs_dir *d, struct fs_entry *e);   /* 1 = entry */
void fs_dir_close(struct fs_dir *d);
int  fs_stat(const char *path, struct fs_entry *e);       /* 0 = ok */

long fs_open_read(const char *path);           /* handle >= 0, or < 0 */
long fs_open_write(const char *path, int append, uint32_t offset);
long fs_read(long h, void *buf, long n);
long fs_write(long h, const void *buf, long n);
void fs_close(long h);
int  fs_seek(long h, uint32_t off);

/* GEMDOS shows "FATAL FU.PDF" as "FATAL.PDF" (it cuts at the space), a name
 * that finds nothing.  Turn such a shown name into the real one, in place.
 * 1 = done, 0 = nothing hidden, -1 = several files are shown with it. */
int  fs_real_name(char *path, int room);

int  fs_mkdir(const char *path);
int  fs_rmdir(const char *path);
int  fs_delete(const char *path);               /* or the GEMDOS error */
int  fs_rename(const char *from, const char *to);

#endif
