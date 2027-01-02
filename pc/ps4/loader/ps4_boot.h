/* PS4 loader and probe: shared helpers (boot_util.c). Built with the
 * OpenOrbis toolchain as ordinary position-independent PS4 code. */
#ifndef PS4_BOOT_H
#define PS4_BOOT_H

#include <stddef.h>
#include <stdint.h>

/* The kernel's own (FreeBSD) values: the musl headers of the toolchain carry
 * Linux ones for some of these. */
#define K_PROT_READ 1
#define K_PROT_WRITE 2
#define K_PROT_EXEC 4
#define K_MAP_SHARED 0x1
#define K_MAP_PRIVATE 0x2
#define K_MAP_FIXED 0x10
#define K_MAP_NO_OVERWRITE 0x80
#define K_MAP_ANON 0x1000
#define K_PAGE 0x4000u

#define K_SIGILL 4
#define K_SIGTRAP 5
#define K_SIGFPE 8
#define K_SIGBUS 10
#define K_SIGSEGV 11

/* text screen, 1280x720; every line also goes to the log file and to stdout */
int scr_open(void);
void scr_color(uint32_t rgb);
void scr_line(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void scr_flush(void);
void scr_clear(void);                   /* menus: start an empty screen */
void scr_hold(int on);                  /* 1: lines wait, unlogged; 0: show them */
extern int scr_video;                   /* sceVideoOut handle, -1 = none */
extern int32_t scr_user;

int log_open(const char *name);         /* in the first writable data folder */
const char *log_dir(void);              /* that folder, NULL = none */

#define C_TEXT 0xd0d0d0
#define C_GOOD 0x60e070
#define C_BAD 0xff7060
#define C_HEAD 0x70b0ff

#endif
