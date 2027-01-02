/*
 * PC port: the PS2 address windows the game uses as absolute addresses.
 *
 * The game code computes or hard-codes PS2 addresses (documentation/
 * architecture/memory.md): thread stacks at 0x001E5000..0x001F8000, the work
 * area 0x00A80000..0x00C00000, the packet buffers 0x00C00000..0x01000000,
 * upper memory 0x01000000..0x02000000 (EE_RAM_END), the scratchpad at
 * 0x70000000 (SCRATCHPAD_BASE, ~330 uses) and VU0 data memory at 0x11004000
 * (matrix stack, frustum planes). The xgl layer also programs EE hardware
 * registers directly from C (DMAC channels and D_STAT in xgl_dma.c, timer 0,
 * IPU, GIF/VIF status, GS DISPFB2/DISPLAY2/CSR); those pages are mapped as
 * plain memory for now, so writes land and reads return what was written --
 * a DMA started there never completes (CHCR.STR stays set) until step 3
 * emulates the DMAC/GIF/VIF/GS behind them. Instead of rewriting those sites, the PC
 * executable (32-bit, non-PIE, loaded at 0x08048000) maps the same windows at
 * the same addresses before main() runs.
 */
#include <errno.h>
#include <sys/mman.h>

#include "pc_platform.h"

#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif

static const struct {
    uintptr_t base;
    size_t size;
    const char *what;
} pc_windows[] = {
    { 0x00100000u, 0x01F00000u, "EE RAM window 0x00100000-0x02000000" },
    { 0x10000000u, 0x00010000u, "EE hardware registers (timers, IPU, GIF, VIF, DMAC) - plain RAM" },
    { 0x11000000u, 0x00010000u, "VU0/VU1 micro and data memory" },
    { 0x12000000u, 0x00002000u, "GS privileged registers - plain RAM" },
    { 0x70000000u, 0x00004000u, "scratchpad" },
};

#if defined(__x86_64__) && !defined(XENO_PS4)
#include <sys/personality.h>
#include <unistd.h>
#endif

/* set when an EE window (or the RAM mirror) could not be mapped at its address */
static int pc_map_failed;

#if defined(__x86_64__) && !defined(XENO_PS4)
/* A 64-bit process's brk heap starts anywhere in the 1 GB above the
 * executable (an i386 one's within 32 MB), so now and then it sits on an EE
 * window. Then run once more without address randomization: the heap follows
 * the executable, below the windows. */
static void pc_rerun_without_aslr(void)
{
    static char cmd[65536], *args[256];
    int pers = personality(0xffffffff), n = 0;
    FILE *f;
    size_t len, i;

    if (pers == -1 || (pers & ADDR_NO_RANDOMIZE))
        return;
    /* The whole command line, not main's argv: started through a bundled
     * loader (the AppImage: ld-linux --library-path ... xenosaga),
     * /proc/self/exe is the loader and needs its own arguments back. */
    f = fopen("/proc/self/cmdline", "rb");
    if (!f)
        return;
    len = fread(cmd, 1, sizeof(cmd) - 1, f);
    fclose(f);
    if (len == 0 || len == sizeof(cmd) - 1)
        return;
    for (i = 0; i < len; i += strlen(cmd + i) + 1) {
        if (n == (int)(sizeof(args) / sizeof(args[0])) - 1)
            return;
        args[n++] = cmd + i;
    }
    if (personality(pers | ADDR_NO_RANDOMIZE) == -1)
        return;
    fprintf(stderr, "[pc] an EE window is taken: starting again without address randomization\n");
    execv("/proc/self/exe", args);
    personality(pers);          /* exec failed: carry on as is */
}
#endif

#ifndef XENO_PS4                        /* there the loader maps them (pc/ps4/loader/main.c) */
__attribute__((constructor(101))) static void pc_memory_init(void)
{
    size_t i;

    for (i = 0; i < sizeof(pc_windows) / sizeof(pc_windows[0]); i++) {
        void *want = (void *)pc_windows[i].base;
        void *got = mmap(want, pc_windows[i].size, PROT_READ | PROT_WRITE,
                         MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);

        if (got != want) {
            fprintf(stderr, "[pc] cannot map %s at %p (%s)\n", pc_windows[i].what, want,
                    got == MAP_FAILED ? strerror(errno) : "placed elsewhere");
            if (got != MAP_FAILED)
                munmap(got, pc_windows[i].size);
            pc_map_failed = 1;
        }
    }
#ifdef __x86_64__
    if (pc_map_failed)
        pc_rerun_without_aslr();
#endif
}
#endif

/* ---- memory and stacks the game code can address (pc_platform.h) ---- */

#ifdef __x86_64__
#include <ucontext.h>
#define PC_MAP_LOW MAP_32BIT
#else
#define PC_MAP_LOW 0
#endif

void *pc_low_alloc(size_t size)
{
    void *p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | PC_MAP_LOW, -1, 0);

    if (p == MAP_FAILED) {
        fprintf(stderr, "[pc] cannot map %zu bytes of low memory (%s)\n", size, strerror(errno));
        return NULL;
    }
    return p;
}

void pc_low_free(void *p, size_t size)
{
    if (p)
        munmap(p, size);
}

#define PC_GAME_PTHREAD_STACK (8u << 20)

int pc_pthread_create_game(pthread_t *t, void *(*fn)(void *), void *arg)
{
#ifdef __x86_64__
    pthread_attr_t attr;
    void *stack = pc_low_alloc(PC_GAME_PTHREAD_STACK);
    int r;

    if (!stack)
        return -1;
    pthread_attr_init(&attr);
    pthread_attr_setstack(&attr, stack, PC_GAME_PTHREAD_STACK);
    r = pthread_create(t, &attr, fn, arg);
    pthread_attr_destroy(&attr);
    if (r != 0)
        pc_low_free(stack, PC_GAME_PTHREAD_STACK);
    return r;
#else
    return pthread_create(t, NULL, fn, arg);
#endif
}

#ifdef __x86_64__
/* The game's main() is x32 code: it runs on a stack below 4 GB, with an argv
 * of 32-bit pointers to low copies of the arguments (linked with
 * -Wl,--wrap=main, so the C runtime calls __wrap_main). */
int __real_main(int argc, uint32_t *argv);    /* the game's main (x32: 32-bit argv) */

static ucontext_t main_host_ctx, main_game_ctx;
static int main_argc, main_ret;
static uint32_t *main_argv32;

static void main_on_low_stack(void)
{
    main_ret = __real_main(main_argc, main_argv32);
}

int __wrap_main(int argc, char **argv)
{
    const size_t stack = 16u << 20;
    size_t strings = 0;
    char *s;
    int i;

    for (i = 0; i < argc; i++)
        strings += strlen(argv[i]) + 1;
    main_argv32 = pc_low_alloc((argc + 1) * sizeof(uint32_t) + strings);
    if (!main_argv32)
        return 1;
    s = (char *)(main_argv32 + argc + 1);
    for (i = 0; i < argc; i++) {
        main_argv32[i] = PC_GADDR(s);
        s = stpcpy(s, argv[i]) + 1;
    }
    main_argc = argc;
    getcontext(&main_game_ctx);
    main_game_ctx.uc_stack.ss_sp = pc_low_alloc(stack);
    main_game_ctx.uc_stack.ss_size = stack;
    main_game_ctx.uc_link = &main_host_ctx;
    if (!main_game_ctx.uc_stack.ss_sp)
        return 1;
    makecontext(&main_game_ctx, main_on_low_stack, 0);
    swapcontext(&main_host_ctx, &main_game_ctx);
    return main_ret;
}
#endif
