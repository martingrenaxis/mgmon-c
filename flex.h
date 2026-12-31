/*
 * FLEX under the 6809 simulator, and the drives it uses. See flex.c.
 */

#define FLEX_SECSZ    256
#define FLEX_DRIVES   4        /* 0 = RAM floppy, 1-3 = .dsk files */

struct flex_drive
{
  FILE *fil;                   /* NULL = nothing mounted */
  char  name[256];
  char  label[12];
  int   max_track;
  int   max_sector;            /* sectors per track */
  int   readonly;
};

extern struct flex_drive flex_drv[FLEX_DRIVES];

/* 1 while FLEX runs. do_run() then leaves ESC to FLEX and uses flex_poll()
   to look for Ctrl-] instead. do_run() clears it when it stops. */
extern int flex_running;

int  flex_ram_init(void);
int  flex_mount(int drive, const char *name);
int  flex_drv_read(int drive, int track, int sector, byte *buf);
int  flex_drv_write(int drive, int track, int sector, const byte *buf);
int  flex_unread(void);
void flex_poll(void);
void flex_hostfn(byte fn);
void do_flex(void);
