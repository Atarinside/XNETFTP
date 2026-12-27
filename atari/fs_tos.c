/*
 * XNETFTP - fs.h on GEMDOS.
 * Copyright (c) 2026 Haltero / Abstract.  MIT licence, see LICENSE.
 */
#include <string.h>
#include <osbind.h>
#include "../src/fs.h"

/* GEMDOS disk transfer area */
struct dta { char res[21]; char attr; unsigned short time, date; unsigned long size; char name[14]; };
#define A_DIR   0x10
#define A_HIDE  0x06          /* hidden, system */
#define A_RO    0x01
#define A_LABEL 0x08

uint32_t fs_drives(void) { return (uint32_t)Drvmap(); }

static void fill(struct fs_entry *e, const struct dta *d)
{
  strncpy(e->name, d->name, 13); e->name[13] = 0;
  e->size  = d->size;
  e->isdir = (d->attr & A_DIR) != 0;
  if (e->isdir) e->size = 0;
  e->readonly = (d->attr & A_RO) != 0;
  e->year = (d->date >> 9) + 1980; e->mon = (d->date >> 5) & 15; e->day = d->date & 31;
  if (e->mon < 1 || e->mon > 12) e->mon = 1;
  if (e->day < 1) e->day = 1;
  e->hour = d->time >> 11; e->min = (d->time >> 5) & 63; e->sec = (d->time & 31) * 2;
}

int fs_dir_open(struct fs_dir *d, const char *dir)
{
  size_t n = strlen(dir);
  if (n + 5 > sizeof(d->path)) return -1;
  strcpy(d->path, dir);
  if (d->path[n - 1] != '\\') d->path[n++] = '\\';
  strcpy(d->path + n, "*.*");
  d->first = 1;
  return 0;
}

int fs_dir_next(struct fs_dir *d, struct fs_entry *e)
{
  struct dta *t = (struct dta *)d->opaque;
  void *old = (void *)Fgetdta();
  long r;
  Fsetdta((void *)t);
  do {
    r = d->first ? Fsfirst(d->path, A_DIR | A_HIDE) : Fsnext();
    d->first = 0;
  } while (r == 0 && (t->attr & A_LABEL));
  Fsetdta(old);
  if (r) return 0;
  fill(e, t);
  return 1;
}

void fs_dir_close(struct fs_dir *d) { (void)d; }

int fs_stat(const char *path, struct fs_entry *e)
{
  long mem[12];
  struct dta *t = (struct dta *)mem;
  void *old = (void *)Fgetdta();
  long r;
  Fsetdta((void *)t);
  r = Fsfirst(path, A_DIR | A_HIDE);
  Fsetdta(old);
  if (r) return -1;
  fill(e, t);
  return 0;
}

long fs_open_read(const char *path) { return Fopen(path, 0); }

long fs_open_write(const char *path, int append, uint32_t offset)
{
  long h, end;
  if (!append && !offset) return Fcreate(path, 0);
  h = Fopen(path, 2);
  if (h < 0) return offset ? h : Fcreate(path, 0);
  end = Fseek(0L, (short)h, 2);
  if (end < 0 || (!append && ((uint32_t)end < offset ||
                              Fseek((long)offset, (short)h, 0) != (long)offset))) {
    Fclose((short)h);
    return -1;
  }
  return h;
}

long fs_read(long h, void *buf, long n)        { return Fread((short)h, n, buf); }
long fs_write(long h, const void *buf, long n) { return Fwrite((short)h, n, buf); }
void fs_close(long h) { Fclose((short)h); }
int  fs_seek(long h, uint32_t off) { return Fseek((long)off, (short)h, 0) == (long)off ? 0 : -1; }

/* "FATAL" -> "FATAL ??": the character where the shown name was cut is a
 * space, what follows is unknown */
static char *hidden(char *o, const char *a, int n, int full)
{
  int i;
  for (i = 0; i < full; i++) *o++ = i < n ? a[i] : i == n ? ' ' : '?';
  return o;
}

int fs_real_name(char *path, int room)
{
  static const char order[] = " ETAOINSRHLDCUMFPGWYBVKXJQZ0123456789_-!#$%&'()@^`{}~+,;=[]<>|\"/";
  char *name = strrchr(path, '\\'), *dot, *o, *q, *w;
  char pat[180];
  long mem[12], r;
  struct dta *t = (struct dta *)mem;
  void *old;
  int nb, ne, found = 0, c;
  if (!name || !name[1] || strpbrk(name, "*? ")) return 0;
  name++;
  dot = strchr(name, '.');
  nb = dot ? (int)(dot - name) : (int)strlen(name);
  ne = dot ? (int)strlen(dot + 1) : 0;
  if (nb < 1 || nb > 8 || ne > 3 || (dot && strchr(dot + 1, '.'))) return 0;
  if ((int)(name - path) + 14 > (int)sizeof(pat) || (int)(name - path) + 14 > room) return 0;
  memcpy(pat, path, (size_t)(name - path));
  w = pat + (name - path);
  o = hidden(w, name, nb, 8);
  *o++ = '.';
  *hidden(o, dot ? dot + 1 : "", ne, 3) = 0;

  old = (void *)Fgetdta();
  Fsetdta((void *)t);
  for (r = Fsfirst(pat, A_DIR | A_HIDE); r == 0; r = Fsnext())
    if (!(t->attr & A_LABEL)) found++;
  if (found == 1) {
    /* GEMDOS only searches with '?': find the letters one by one */
    for (q = w; *q && found == 1; q++) {
      if (*q != '?') continue;
      for (c = 0; c < (int)sizeof(order) - 1 + 128; c++) {
        *q = c < (int)sizeof(order) - 1 ? order[c] : (char)(128 + c - ((int)sizeof(order) - 1));
        if (Fsfirst(pat, A_DIR | A_HIDE) == 0) break;
      }
      if (c == (int)sizeof(order) - 1 + 128) found = 0;
    }
  }
  Fsetdta(old);
  if (found != 1) return found ? -1 : 0;
  /* without the spaces at the end of the two parts */
  for (q = w; *q != '.' || q < w + 8; q++) ;
  for (o = q; o > w && o[-1] == ' '; o--) ;
  memmove(o, q, strlen(q) + 1);
  for (q = o + strlen(o); q > w && (q[-1] == ' ' || q[-1] == '.'); ) *--q = 0;
  strcpy(name, w);
  return 1;
}

int fs_mkdir(const char *path)  { return Dcreate(path) ? -1 : 0; }
int fs_rmdir(const char *path)  { return Ddelete(path) ? -1 : 0; }

/* The client asked for it: a read-only file is deleted too, as usual with
 * FTP servers (GEMDOS refuses until the attribute is cleared). */
int fs_delete(const char *path)
{
  long a, r = Fdelete(path);
  if (r == 0) return 0;
  a = Fattrib(path, 0, 0);
  if (a < 0 || !(a & A_RO)) return (int)r;
  Fattrib(path, 1, (short)(a & 0x26));
  r = Fdelete(path);
  if (r) Fattrib(path, 1, (short)(a & 0x27));
  return (int)r;
}
int fs_rename(const char *from, const char *to) { return Frename(0, from, to) ? -1 : 0; }
