/*
 * PS4 build: force-included before every platform source (pc/src) of the game
 * image. The toolchain's musl headers lack or misdefine a few things the
 * platform layer uses; the functions behind them are in pc/ps4/loader/runtime.c.
 */
#ifndef PS4_COMPAT_H
#define PS4_COMPAT_H
#ifndef __ASSEMBLER__

#define MAP_32BIT 0x40                  /* our own flag: mmap in runtime.c places it below 2 GB */

/* runtime.c: called by a thread about itself. The heavy threads get a core
 * each: the PS4 does not move threads off a crowded core by itself. */
enum { THREAD_GAME, THREAD_DEVICE, THREAD_GIF, THREAD_WORKER, THREAD_IOP, THREAD_SOUND, THREAD_BEAT };
#ifndef PS4_RUNTIME_H
int thread_role(int role, int k);
void speed_note(unsigned game_frames, unsigned vblanks, void (*dump)(void));
void load_note(unsigned game_frames, const unsigned long long *ticks);
#endif

/* in newer SDL2 headers than the toolchain's */
#define SDL_HINT_VIDEODRIVER "SDL_VIDEODRIVER"
#define SDL_clamp(x, a, b) (((x) < (a)) ? (a) : (((x) > (b)) ? (b) : (x)))

#endif
#endif
