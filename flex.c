/*
 *
 * FLEX 9.0 under the 6809 simulator - the "flex" command.
 *
 * FLEX itself is flex.s1, and drive 0 starts as a copy of mg-flex.dsk. The
 * Makefile puts both inside the program (flexdata.h), so "flex" works in any
 * directory. Replace the files and run make to change them.
 *
 *   Drive 0    RAM floppy. It lives until mgmon exits: a new "flex" keeps
 *              it, but nothing is ever written back to mg-flex.dsk.
 *   Drive 1-3  .dsk files mounted with "dskfile". FLEX writes straight to
 *              the file.
 *
 * FLEX's console and disk drivers are replaced by stubs of three bytes:
 * $38, function number, RTS. $38 is an illegal opcode that sim09.c sends to
 * flex_hostfn() here, like the other host I/O pseudo-instructions.
 *
 * FLEX uses the simulator's normal memory, $0000-$DFFF.
 *
 */

#include "typedef.h"
#include "mgmon.h"
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/select.h>
#include "flex.h"
#include "flexdata.h"          /* mg_flex_dsk[], flex_s1[] - made by the Makefile */

extern unint16 ix[7];
extern int c,v,n,z;

void do_run(void);
void prtmsg(char *string);

struct flex_drive flex_drv[FLEX_DRIVES];
int flex_running;

static int cur_drive;          /* the one FLEX selected last */

/* Host functions, the byte after opcode $38 */
enum { FN_INCHNE, FN_INCH, FN_OUTCH, FN_STAT, FN_READ, FN_WRITE,
       FN_DRIVE, FN_CHKRDY, FN_OK };

/* Errors in B from the disk driver, see the FLEX Adaptation Guide */
#define ERR_PROTECT   0x40
#define ERR_NOSECTOR  0x10
#define ERR_NOTREADY  0x80
#define ERR_NODRIVE   0x0F

#define KEY_LEAVE     0x1D     /* Ctrl-] */

/* ------------------------------ Drives ------------------------------- */

/*
 * Reads the System Information Record of an open image and makes it the
 * given drive. The old image, if any, stays when the new one is no good.
 * Returns 0 if ok.
 */
static int drv_set(int drive, FILE *f, const char *name, int readonly)
{
  struct flex_drive *d = &flex_drv[drive];
  byte sir[FLEX_SECSZ];
  int  i;

  if (fseek(f, 2L * FLEX_SECSZ, SEEK_SET) != 0 ||
      fread(sir, 1, FLEX_SECSZ, f) != FLEX_SECSZ || sir[39] == 0)
  {
    fclose(f);
    return(-1);
  }
  if (d->fil != NULL)
    fclose(d->fil);
  d->fil = f;
  d->readonly = readonly;
  d->max_track  = sir[38];
  d->max_sector = sir[39];
  snprintf(d->name, sizeof(d->name), "%s", name);
  memcpy(d->label, &sir[16], 11);
  for (i = 11; i > 0 && (d->label[i - 1] == ' ' || d->label[i - 1] == 0); i--)
    ;
  d->label[i] = '\0';
  for (i--; i >= 0; i--)
    if (d->label[i] < 32 || d->label[i] > 126)
      d->label[i] = '.';
  return(0);
}

/* Puts the built-in image in drive 0, the first time only. */
int flex_ram_init(void)
{
  FILE *f;

  if (flex_drv[0].fil != NULL)
    return(0);
  f = fmemopen(mg_flex_dsk, mg_flex_dsk_len, "r+b");
  if (f == NULL)
    return(-1);
  return(drv_set(0, f, "built-in", 0));
}

/* Mounts a .dsk file. Returns 0 = ok, -1 = no such file, -2 = not a FLEX disk. */
int flex_mount(int drive, const char *name)
{
  FILE *f;
  int   readonly = 0;

  f = fopen(name, "r+b");
  if (f == NULL)
  {
    f = fopen(name, "rb");
    readonly = 1;
  }
  if (f == NULL)
    return(-1);
  return(drv_set(drive, f, name, readonly) ? -2 : 0);
}

/* Goes to a sector. Returns 0, or the FLEX error if it is not on the disk. */
static int drv_seek(int drive, int track, int sector)
{
  struct flex_drive *d = &flex_drv[drive];

  if (d->fil == NULL)
    return(ERR_NOTREADY);
  if (track < 0 || track > d->max_track || sector < 1 || sector > d->max_sector)
    return(ERR_NOSECTOR);
  if (fseek(d->fil, ((long)track * d->max_sector + sector - 1) * FLEX_SECSZ, SEEK_SET) != 0)
    return(ERR_NOSECTOR);
  return(0);
}

int flex_drv_read(int drive, int track, int sector, byte *buf)
{
  int e = drv_seek(drive, track, sector);

  if (e == 0 && fread(buf, 1, FLEX_SECSZ, flex_drv[drive].fil) != FLEX_SECSZ)
    e = ERR_NOSECTOR;
  return(e);
}

int flex_drv_write(int drive, int track, int sector, const byte *buf)
{
  FILE *f = flex_drv[drive].fil;
  int   e = drv_seek(drive, track, sector);

  if (e != 0)
    return(e);
  if (flex_drv[drive].readonly)
    return(ERR_PROTECT);
  if (fwrite(buf, 1, FLEX_SECSZ, f) != FLEX_SECSZ || fflush(f) != 0)
    return(ERR_NOSECTOR);
  return(0);
}

/* ------------------------------ Console ------------------------------ */

/* Keys typed ahead. What FLEX has not read when it stops goes to mgmon. */
static byte keys[256];
static int  key_in, key_out;

/* Takes the oldest key, -1 if there is none. getchr() in mgmon.c uses it. */
int flex_unread(void)
{
  if (key_out == key_in)
    return(-1);
  return(keys[key_out++ & 255]);
}

static int  key_eof;           /* the input has ended, e.g. a pipe */

/* Reads one key. Ctrl-] stops the simulator. */
static void key_read(void)
{
  byte ch;

  if (read(STDIN_FILENO, &ch, 1) != 1)
  {
    key_eof = 1;
    return;
  }
  if (ch == KEY_LEAVE)
  {
    bryt = 39;
    return;
  }
  if (ch == 127)               /* the Mac's backspace key */
    ch = 8;
  keys[key_in++ & 255] = ch;
}

/* Fetches the keys that are waiting, never blocks. */
void flex_poll(void)
{
  fd_set fds;
  struct timeval tv;

  while (bryt != 39 && !key_eof && key_in - key_out < 256)
  {
    FD_ZERO(&fds);
    FD_SET(STDIN_FILENO, &fds);
    tv.tv_sec = tv.tv_usec = 0;
    if (select(STDIN_FILENO + 1, &fds, NULL, NULL, &tv) <= 0)
      return;
    key_read();
  }
}

/* ----------------------------- $38 opcode ---------------------------- */

static void drv_result(int e)
{
  accu[0] = e;
  z = (e == 0);
  c = (e != 0);
  n = (e >= 0x80);
  v = 0;
}

void flex_hostfn(byte fn)
{
  static int adm_state, adm_row;
  byte buf[FLEX_SECSZ];
  int  i, e;

  flex_running = 1;            /* also when "run" continues a stopped FLEX */

  switch(fn)
  {
  case FN_INCHNE:              /* A = key, waits for it */
  case FN_INCH:                /* the same, with echo */
    while (key_out == key_in && bryt != 39 && !key_eof)
      key_read();
    if (key_out == key_in)
    {
      bryt = 39;               /* stopped by Ctrl-], or no more input */
      pc -= 2;                 /* "run" then waits for the key again */
      return;
    }
    accu[1] = flex_unread() & 0x7F;
    if (fn == FN_INCH)
      adm3a_putc(&adm_state, &adm_row, accu[1]);
    break;
  case FN_OUTCH:               /* print A */
    adm3a_putc(&adm_state, &adm_row, accu[1] & 0x7F);
    break;
  case FN_STAT:                /* Z = 0 if a key is waiting */
    flex_poll();
    z = (key_out == key_in);
    n = v = 0;
    break;
  case FN_READ:                /* A = track, B = sector, X = buffer */
    e = flex_drv_read(cur_drive, accu[1], accu[0], buf);
    for (i = 0; e == 0 && i < FLEX_SECSZ; i++)
      mem[(unint16)(ix[0] + i)] = buf[i];
    drv_result(e);
    break;
  case FN_WRITE:
    for (i = 0; i < FLEX_SECSZ; i++)
      buf[i] = mem[(unint16)(ix[0] + i)];
    drv_result(flex_drv_write(cur_drive, accu[1], accu[0], buf));
    break;
  case FN_DRIVE:               /* X = FCB, the drive number is in 3,X */
  case FN_CHKRDY:
    i = mem[(unint16)(ix[0] + 3)];
    if (i >= FLEX_DRIVES)
      drv_result(fn == FN_DRIVE ? ERR_NODRIVE : ERR_NOTREADY);
    else
    {
      cur_drive = i;
      drv_result(fn == FN_CHKRDY && flex_drv[i].fil == NULL ? ERR_NOTREADY : 0);
    }
    break;
  case FN_OK:                  /* nothing to do for this one */
    drv_result(0);
    break;
  default:
    prtmsg("Undefined instruction\n");
    break;
  }
}

/* ------------------------------- Boot -------------------------------- */

static void put(unint16 adr, int data)
{
  mem[adr] = data;
}

static void put16(unint16 adr, int data)
{
  put(adr, data >> 8);
  put(adr + 1, data & 0xFF);
}

static int hexval(const unsigned char *p, int digits)
{
  int val = 0;

  while (digits-- > 0)
  {
    val = val * 16 + (*p <= '9' ? *p - '0' : (*p & 0xDF) - 'A' + 10);
    p++;
  }
  return(val);
}

/* Loads the built-in S1 file. */
static void load_core(void)
{
  unsigned int p, end;
  int i, len, adr;

  for (p = 0; p + 10 <= flex_s1_len; p = end + 1)
  {
    for (end = p; end < flex_s1_len && flex_s1[end] != '\n'; end++)
      ;
    if (flex_s1[p] != 'S' || flex_s1[p + 1] != '1')
      continue;
    len = hexval(&flex_s1[p + 2], 2) - 3;
    adr = hexval(&flex_s1[p + 4], 4);
    for (i = 0; i < len && p + 10 + 2 * i <= end; i++)
      put(adr + i, hexval(&flex_s1[p + 8 + 2 * i], 2));
  }
}

/* Writes one driver stub: $38, function, RTS. Returns its address. */
static unint16 stub(int fn)
{
  unint16 adr = 0xD370 + 3 * fn;

  put(adr, 0x38);
  put(adr + 1, fn);
  put(adr + 2, 0x39);
  return(adr);
}

static void install_drivers(void)
{
  /* The disk driver's jump table, $DE00: READ WRITE VERIFY RESTORE DRIVE
     CHKRDY QUICK INIT WARM SEEK */
  static const byte disk[] = { FN_READ, FN_WRITE, FN_OK, FN_DRIVE, FN_DRIVE,
                               FN_CHKRDY, FN_CHKRDY, FN_OK, FN_OK, FN_OK };
  unint16 rts, brk, dummy;
  int i;

  for (i = 0; i <= FN_OK; i++)
    stub(i);
  for (i = 0; i < 10; i++)
  {
    put(0xDE00 + 3 * i, 0x7E);                          /* JMP */
    put16(0xDE01 + 3 * i, stub(disk[i]));
  }

  rts = 0xD3A0;    put(rts, 0x39);
  put(0xD3A1, 0x3B);                                    /* RTI */
  brk = 0xD3A2;    put(brk, 0x05);                      /* break: back to mgmon */
  put(0xD3A3, 0x7E);                                    /* and if continued: */
  put16(0xD3A4, 0xCD03);                                /* FLEX warm start */
  dummy = 0xD3A6;                                       /* unused vector cells */

  /* The console driver's address table */
  put16(0xD3E5, stub(FN_INCHNE));
  put16(0xD3E7, 0xD3A1);                                /* IHNDLR */
  put16(0xD3E9, dummy);                                 /* SWIVEC */
  put16(0xD3EB, dummy);                                 /* IRQVEC */
  put16(0xD3ED, rts);                                   /* TMOFF: no printer */
  put16(0xD3EF, rts);                                   /* TMON   spooling */
  put16(0xD3F1, rts);                                   /* TMINT */
  put16(0xD3F3, brk);                                   /* MONITR: FLEX's MON */
  put16(0xD3F5, rts);                                   /* TINIT */
  put16(0xD3F7, stub(FN_STAT));
  put16(0xD3F9, stub(FN_OUTCH));
  put16(0xD3FB, stub(FN_INCH));
}

/* The same patches as sdflex.s09's PATCHFLEX and PATCH_SKIP_DATEPROMPT. */
static void patch_core(void)
{
  time_t now = time(NULL);
  struct tm *t = localtime(&now);

  put(0xCA3E, 0xBF);           /* STX MEMEND, was a call to the old monitor */
  put16(0xCA3F, 0xCC2B);

  put(0xCC0E, t->tm_mon + 1);  /* the date, instead of asking for it */
  put(0xCC0F, t->tm_mday);
  put(0xCC10, t->tm_year % 100);
  put(0xCA50, 0x7E);
  put16(0xCA51, 0xCA6E);
}

/*
 * True if our driver stubs and date patch are still sitting in memory, i.e.
 * FLEX looks like it is still resident from an earlier "flex". Rudimentary:
 * just a few bytes we wrote ourselves, in a few different places.
 */
static int flex_present(void)
{
  return(mem[0xD370] == 0x38 && mem[0xD371] == FN_INCHNE && mem[0xD372] == 0x39 &&
         mem[0xD3E5] == 0xD3 && mem[0xD3E6] == 0x70 &&
         mem[0xCA3E] == 0xBF);
}

/*
 *
 * Boot FLEX, or warm-start it if it is already in RAM. Returns when FLEX's
 * MON command or Ctrl-] is used.
 *
 * Syntax: flex
 *
 */

void do_flex(void)
{
  if (flex_ram_init() != 0)
  {
    prtmsg("The built-in FLEX disk is not usable\n");
    return;
  }

  if (flex_present())
  {
    pc = 0xCD03;                 /* FLEX's warm start, already loaded */
    prtmsg("FLEX is already in RAM. MON or Ctrl-] returns to mgmon.\n");
  }
  else
  {
    load_core();
    install_drivers();
    patch_core();

    cur_drive = 0;
    ix[0] = ix[1] = ix[2] = 0;
    ix[3] = 0xC07F;
    accu[0] = accu[1] = accu[2] = accu[3] = 0;
    c = v = n = z = 0;
    pc = 0xCD00;                 /* FLEX's cold start */

    prtmsg("Drive 0 is built-in (RAM floppy). MON or Ctrl-] returns to mgmon.\n");
  }

  key_eof = 0;
  flex_running = 1;
  do_run();
  prtmsg("\n");
}
