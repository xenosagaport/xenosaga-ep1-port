/* PS4 loader: what the image's imports resolve to besides the C library. */
#ifndef PS4_RUNTIME_H
#define PS4_RUNTIME_H
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

/* The log, for the loader and (build.py) the game's stdout and stderr:
 * freopen() silently loses everything with the toolchain's C library. */
extern FILE *ps4_stderr, *ps4_stdout;
#undef stderr
#define stderr ps4_stderr
void rt_log_init(void);                 /* first thing in main */
void rt_log_open(const char *path);
void rt_log_sync(void);                 /* to the disk, now */
void rt_mark(const char *path, int on); /* makes a small file, or removes it */

int rt_map_fixed(uintptr_t at, size_t len, int prot, int replace);
extern volatile int rt_stopped;         /* set by rt_fatal: nothing else may draw, play or start */
void rt_park(void);                     /* called by the other threads: never returns once rt_stopped */
void rt_fatal(const char *title, const char *fmt, ...) __attribute__((noreturn, format(printf, 2, 3)));

/* screen shared with the text console (boot_util.c) */
#define FB_W 1280
#define FB_H 720
uint32_t *scr_back(void);               /* the buffer to draw into, B8G8R8A8 */
void scr_present(void);
void scr_text(uint32_t *p, int px, int py, const char *s, uint32_t rgb);
void scr_text_on(uint32_t *p, int w, int h, int px, int py, const char *s, uint32_t rgb);       /* any size of picture */
#include <pthread.h>
#define SCR_NFB 3                       /* video-out buffers 0.. are the console's, gl.c has the next ones */
void speed_draw(uint32_t *p, int w, int h);     /* sdl.c: the speed in the corner */

uint32_t rt_pad_buttons(void);          /* sdl.c: the pad, before the game runs */
uint32_t rt_press(void);                /* pick.c: waits for a button */
int disc_saved(const char *dir, char *out, size_t n);
void disc_choose(const char *dir, char *out, size_t n, int back);
void setup_run(const char *dir, char *disc, size_t n);          /* setup.c: start screen, settings, disc */
int ps4_thread_role(int role, int k);   /* ps4_compat.h */
int ps4_pthread_create(pthread_t *t, const pthread_attr_t *attr, void *(*fn)(void *), void *arg);
#endif
