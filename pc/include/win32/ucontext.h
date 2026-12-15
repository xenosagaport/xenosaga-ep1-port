/*
 * PC port, Windows: ucontext on fibers (pc/src/pc_win32.c), as much of it as
 * the two schedulers (pc_kernel.c, pc_iop_kernel.c) use. uc_stack.ss_sp is
 * ignored: a fiber brings its own stack of ss_size bytes, committed at once,
 * because the game's code does not probe the stack page by page.
 */
#ifndef PC_WIN32_UCONTEXT_H
#define PC_WIN32_UCONTEXT_H
#include <stddef.h>

typedef struct {
    void *fiber;
    unsigned int mxcsr;                 /* float rules a new context starts with, as on Linux */
    int own;                            /* created by makecontext: freed when made again */
    void (*entry)(void);
    void *uc_link;                      /* must be NULL */
    struct { void *ss_sp; size_t ss_size; } uc_stack;
} ucontext_t;

int getcontext(ucontext_t *c);
void makecontext(ucontext_t *c, void (*entry)(void), int argc);
int swapcontext(ucontext_t *from, ucontext_t *to);
void pc_win_freecontext(ucontext_t *c);
/* stack range and stack pointer of a context that is not running */
int pc_win_contextstack(const ucontext_t *c, unsigned int *sp, unsigned int *hi);

#endif
