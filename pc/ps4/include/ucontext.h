/* PS4 build: user-level context switches (pc/ps4/image/context.S). */
#ifndef PS4_UCONTEXT_H
#define PS4_UCONTEXT_H
#include <signal.h>

#define getcontext ps4_getcontext
#define makecontext ps4_makecontext
#define swapcontext ps4_swapcontext
int ps4_getcontext(ucontext_t *);
void ps4_makecontext(ucontext_t *, void (*)(void), int, ...);
int ps4_swapcontext(ucontext_t *, const ucontext_t *);
#endif
