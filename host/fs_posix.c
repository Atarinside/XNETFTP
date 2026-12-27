/*
 * XNETFTP - fs.h on POSIX, for tests on a PC.
 * Drive X: is the folder $XNETFTP_ROOT/X (default /tmp/ftproot/X).
 *
 * Copyright (c) 2026 Haltero / Abstract.  MIT licence, see LICENSE.
 */
#define _DEFAULT_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>
#include <time.h>
#include <sys/stat.h>
#include "../src/fs.h"

static const char *root(void)
{
  const char *r = getenv("XNETFTP_ROOT");
  return r ? r : "/tmp/ftproot";
}

static void host_path(const char *n, char *out, size_t len)
{
  char *p;
  snprintf(out, len, "%s/%c/%s", root(), n[0], n[2] == '\\' ? n + 3 : n + 2);
  for (p = out; *p; p++) if (*p == '\\') *p = '/';
}

uint32_t fs_drives(void)
{
  uint32_t m = 0;
  int d;
  char p[512];
  struct stat st;
  for (d = 0; d < 26; d++) {
    snprintf(p, sizeof(p), "%s/%c", root(), 'A' + d);
    if (stat(p, &st) == 0 && S_ISDIR(st.st_mode)) m |= 1UL << d;
  }
  return m;
}

static void fill(struct fs_entry *e, const char *name, const struct stat *st)
{
  struct tm *t = localtime(&st->st_mtime);
  snprintf(e->name, sizeof(e->name), "%s", name);
  e->size = (uint32_t)st->st_size;
  e->isdir = S_ISDIR(st->st_mode);
  e->readonly = !(st->st_mode & 0200);
  e->year = t->tm_year + 1900; e->mon = t->tm_mon + 1; e->day = t->tm_mday;
  e->hour = t->tm_hour; e->min = t->tm_min; e->sec = t->tm_sec;
}

int fs_dir_open(struct fs_dir *d, const char *dir)
{
  char p[512];
  DIR *h;
  host_path(dir, p, sizeof(p));
  h = opendir(p);
  if (!h) return -1;
  memcpy(d->opaque, &h, sizeof(h));
  snprintf(d->path, sizeof(d->path), "%s", p);
  return 0;
}

int fs_dir_next(struct fs_dir *d, struct fs_entry *e)
{
  DIR *h;
  struct dirent *de;
  struct stat st;
  char p[1024];
  memcpy(&h, d->opaque, sizeof(h));
  while ((de = readdir(h))) {
    snprintf(p, sizeof(p), "%s/%s", d->path, de->d_name);
    if (stat(p, &st) == 0) { fill(e, de->d_name, &st); return 1; }
  }
  return 0;
}

void fs_dir_close(struct fs_dir *d)
{
  DIR *h;
  memcpy(&h, d->opaque, sizeof(h));
  if (h) closedir(h);
  memset(d->opaque, 0, sizeof(d->opaque));
}

int fs_stat(const char *path, struct fs_entry *e)
{
  char p[512];
  struct stat st;
  const char *b;
  host_path(path, p, sizeof(p));
  if (stat(p, &st)) return -1;
  b = strrchr(path, '\\');
  fill(e, b ? b + 1 : path, &st);
  return 0;
}

long fs_open_read(const char *path)
{
  char p[512];
  host_path(path, p, sizeof(p));
  return open(p, O_RDONLY);
}

long fs_open_write(const char *path, int append, uint32_t offset)
{
  char p[512];
  int fd;
  host_path(path, p, sizeof(p));
  if (append) return open(p, O_WRONLY | O_CREAT | O_APPEND, 0644);
  if (offset) {
    fd = open(p, O_WRONLY | O_CREAT, 0644);
    if (fd >= 0 && lseek(fd, offset, SEEK_SET) < 0) { close(fd); return -1; }
    return fd;
  }
  return open(p, O_WRONLY | O_CREAT | O_TRUNC, 0644);
}

long fs_read(long h, void *buf, long n)  { return read((int)h, buf, (size_t)n); }
long fs_write(long h, const void *buf, long n) { return write((int)h, buf, (size_t)n); }
void fs_close(long h) { close((int)h); }
int  fs_seek(long h, uint32_t off) { return lseek((int)h, off, SEEK_SET) < 0 ? -1 : 0; }

int fs_mkdir(const char *path) { char p[512]; host_path(path, p, sizeof(p)); return mkdir(p, 0755); }
int fs_rmdir(const char *path) { char p[512]; host_path(path, p, sizeof(p)); return rmdir(p); }
int fs_real_name(char *path, int room) { (void)path; (void)room; return 0; }
int fs_delete(const char *path) { char p[512]; host_path(path, p, sizeof(p)); return unlink(p); }
int fs_rename(const char *from, const char *to)
{
  char a[512], b[512];
  host_path(from, a, sizeof(a)); host_path(to, b, sizeof(b));
  return rename(a, b);
}
