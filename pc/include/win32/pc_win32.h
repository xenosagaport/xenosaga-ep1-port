/*
 * PC port, Windows: force-included into every pc/src file of the Windows build.
 *
 * The platform layer is written against Linux. The few POSIX things it uses
 * that mingw-w64 lacks, or has with other behaviour, are provided here, in
 * the small headers next to this file and in pc/src/pc_win32.c, so that the
 * sources need no #ifdef for them. Keep windows.h out of this header: its
 * names collide with the game's.
 */
#ifndef PC_WIN32_H
#define PC_WIN32_H

#include <direct.h>
#include <fcntl.h>
#include <io.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#define O_CLOEXEC _O_NOINHERIT
#define O_NONBLOCK 0

/* mode bits mean nothing here */
#define mkdir(path, mode) _mkdir(path)
#define fsync(fd) _commit(fd)
#define pause() pc_win_pause()

/* reads at an offset; moves the file position (no caller depends on it) */
ssize_t pc_win_pread(int fd, void *buf, size_t n, int64_t off);
#define pread(fd, buf, n, off) pc_win_pread(fd, buf, n, off)

/* replaces an existing target, like POSIX */
int pc_win_rename(const char *from, const char *to);
#define rename(from, to) pc_win_rename(from, to)

/* Sleep() and winpthreads sleep in 15.6 ms steps; these use a high-resolution timer. */
int pc_win_nanosleep(const struct timespec *t, struct timespec *rest);
int pc_win_usleep(unsigned int us);
void pc_win_pause(void);
#define nanosleep(t, rest) pc_win_nanosleep(t, rest)
#define usleep(us) pc_win_usleep(us)

struct tm *pc_win_localtime_r(const time_t *t, struct tm *out);
#undef localtime_r
#define localtime_r(t, out) pc_win_localtime_r(t, out)

struct tm *pc_win_gmtime_r(const time_t *t, struct tm *out);
#undef gmtime_r
#define gmtime_r(t, out) pc_win_gmtime_r(t, out)

char *pc_win_strcasestr(const char *s, const char *find);
#define strcasestr(s, find) pc_win_strcasestr(s, find)

void pc_win_audio_thread(void);     /* the calling thread feeds the sound device */
int pc_win_memalign(void **out, size_t align, size_t size);   /* freed with _aligned_free() only */
#define posix_memalign(out, align, size) pc_win_memalign(out, align, size)

#define setenv(name, value, overwrite) _putenv_s(name, value)

#define _SC_PAGESIZE 1
#define sysconf(what) ((what) == _SC_PAGESIZE ? 4096L : -1L)

/* futex and CPU count, for pc_gs.c */
void pc_win_wait_on(volatile unsigned int *addr, unsigned int val);
void pc_win_wake_all(volatile unsigned int *addr);
int pc_win_cpus(void);

/* dirent without d_type: the callers stat() on DT_UNKNOWN */
#define DT_UNKNOWN 0
#define DT_DIR 4
#define DT_REG 8

#endif /* PC_WIN32_H */
