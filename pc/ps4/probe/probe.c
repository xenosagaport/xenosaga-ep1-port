/*
 * XenoProbe: asks a real PS4 the questions the port's design depends on and
 * writes the answers to the screen and to probe.txt (see log_open).
 *
 * A test that can crash is announced in probe.state first. If the app dies,
 * starting it again skips that test and carries on with the next one.
 */
#include <orbis/AudioOut.h>
#include <orbis/Pad.h>
#include <orbis/UserService.h>
#include <orbis/VideoOut.h>
#include <orbis/libkernel.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "../loader/ps4_boot.h"

extern char __text_start[];
void *mmap(void *, size_t, int, int, int, off_t);
int mprotect(const void *, size_t, int);
int sceKernelInstallExceptionHandler(int sig, void (*fn)(int, void *));
int sceKernelRemoveExceptionHandler(int sig);
int sceKernelDlsym(int handle, const char *name, void **addr);

/* libkernel functions the toolchain has no link stub for */
static void *kernel_sym(const char *name)
{
    static int h;
    void *p = NULL;

    if (!h)
        h = (int)sceKernelLoadStartModule("libkernel.sprx", 0, NULL, 0, NULL, NULL);
    if (sceKernelDlsym(h, name, &p) != 0 || !p)
        sceKernelDlsym(0x2001, name, &p);
    return p;
}
int flex_avail(size_t *) __asm__("sceKernelAvailableFlexibleMemorySize");

/* ---- crash bookkeeping ---- */

static unsigned char crashed[64];

static void state_add(const char *what, int id)
{
    char p[128];
    FILE *f;

    if (!log_dir())
        return;
    snprintf(p, sizeof(p), "%s/probe.state", log_dir());
    f = fopen(p, "a");
    if (f) {
        fprintf(f, "%s %d\n", what, id);
        fflush(f);
        fsync(fileno(f));
        fclose(f);
    }
}

static void state_read(void)
{
    char p[128], w[16];
    int id;
    FILE *f;

    if (!log_dir())
        return;
    snprintf(p, sizeof(p), "%s/probe.state", log_dir());
    f = fopen(p, "r");
    if (!f)
        return;
    while (fscanf(f, "%15s %d", w, &id) == 2)
        if (id >= 0 && id < 64)
            crashed[id] = !strcmp(w, "start");
    fclose(f);
}

static int begin(int id, const char *what)
{
    scr_color(C_HEAD);
    if (crashed[id]) {
        scr_color(C_BAD);
        scr_line("[%d] %s: CRASHED in an earlier run, skipped", id, what);
        return 0;
    }
    scr_line("[%d] %s", id, what);
    scr_color(C_TEXT);
    state_add("start", id);
    return 1;
}

static void end(int id) { state_add("end", id); }

static void result(int good, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void result(int good, const char *fmt, ...)
{
    char s[400];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(s, sizeof(s), fmt, ap);
    va_end(ap);
    scr_color(good ? C_GOOD : C_BAD);
    scr_line("  %s %s", good ? "OK  " : "FAIL", s);
    scr_color(C_TEXT);
}

/* ---- 1: what this console is, where things are ---- */

static void t_info(void)
{
    OrbisKernelSwVersion v;
    size_t avail = 0, conf = 0;
    int local;

    memset(&v, 0, sizeof(v));
    v.Size = sizeof(v);
    sceKernelGetSystemSwVersion(&v);
    flex_avail(&avail);
    {
        int (*cf)(size_t *) = kernel_sym("sceKernelConfiguredFlexibleMemorySize");

        if (cf)
            cf(&conf);
    }
    scr_line("  system software %s (0x%08x), Pro: %d, CPU %d MHz", v.VersionString, v.Version,
             (int)sceKernelIsNeoMode(), (int)(sceKernelGetCpuFrequency() / 1000000));
    scr_line("  direct memory %zu MB, flexible memory %zu MB (free %zu MB)", sceKernelGetDirectMemorySize() >> 20,
             conf >> 20, avail >> 20);
    scr_line("  program at %p, stack %p, malloc %p, libkernel %p", (void *)__text_start, (void *)&local,
             malloc(100), (void *)&sceKernelUsleep);
    result((uintptr_t)__text_start < 0x100000000ull, "the program is loaded %s 4 GB",
           (uintptr_t)__text_start < 0x100000000ull ? "below" : "above");
}

static void t_map(void)
{
    uintptr_t a = 0;
    int n = 0;

    while (n < 60) {
        OrbisKernelVirtualQueryInfo i;

        memset(&i, 0, sizeof(i));
        if (sceKernelVirtualQuery((void *)a, 1, &i, sizeof(i)) != 0 || (uintptr_t)i.unk01 >= 0x200000000ull)
            break;
        scr_line("  %09lx-%09lx prot %x %s%s%s", (unsigned long)(uintptr_t)i.unk01,
                 (unsigned long)(uintptr_t)i.unk02, (unsigned)i.unk04, i.isStack ? "stack " : "",
                 i.isDirectMemory ? "direct " : i.isFlexibleMemory ? "flexible " : "", i.name);
        if ((uintptr_t)i.unk02 <= a)
            break;
        a = (uintptr_t)i.unk02;
        n++;
    }
}

/* ---- 3: folders ---- */

static void t_paths(void)
{
    static const char *const p[] = { "/app0", "/data", "/mnt/usb0", "/mnt/usb1", "/user/data", "/download0",
                                     "/temp0", "/mnt/disc", "/hostapp" };
    unsigned i;

    for (i = 0; i < sizeof(p) / sizeof(p[0]); i++) {
        struct stat st;
        char f[96];
        int there = stat(p[i], &st) == 0, wr = 0, big = -1;
        FILE *h;

        snprintf(f, sizeof(f), "%s/xenoprobe.tmp", p[i]);
        h = there ? fopen(f, "wb") : NULL;
        if (h) {
            wr = fwrite("x", 1, 1, h) == 1;
            wr &= fclose(h) == 0;
            big = stat(f, &st) == 0 ? (int)st.st_size : -2;
            unlink(f);
        }
        scr_line("  %-12s %s %s (size check %d)", p[i], there ? "exists" : "missing", wr ? "writable" : "", big);
    }
}

/* ---- 4..: memory ---- */

static const struct { uintptr_t at; size_t len; const char *what; } win[] = {
    { 0x00100000, 0x00300000, "PS2 memory, low part" },
    { 0x00a80000, 0x01580000, "PS2 memory, work area" },
    { 0x10000000, 0x00010000, "PS2 registers" },
    { 0x11000000, 0x00010000, "VU memory" },
    { 0x12000000, 0x00004000, "GS registers" },
    { 0x70000000, 0x00004000, "scratchpad" },
    { 0x08000000, 0x01000000, "game image" },
    { 0x20000000, 0x00800000, "low stacks" },
};

static void t_windows(void)
{
    unsigned i;

    for (i = 0; i < sizeof(win) / sizeof(win[0]); i++) {
        void *p = (void *)win[i].at, *q;
        int r = sceKernelMapNamedFlexibleMemory(&p, win[i].len, 3, K_MAP_FIXED | K_MAP_NO_OVERWRITE, "xeno");
        const char *how = "flexible";

        if (r != 0 || p != (void *)win[i].at) {
            q = mmap((void *)win[i].at, win[i].len, 3, K_MAP_PRIVATE | K_MAP_ANON | K_MAP_FIXED | K_MAP_NO_OVERWRITE,
                     -1, 0);
            p = q == (void *)-1 ? NULL : q;
            how = "mmap";
        }
        if (p != (void *)win[i].at && win[i].at > 0x400000) {       /* over a reservation? */
            p = (void *)win[i].at;
            r = sceKernelMapNamedFlexibleMemory(&p, win[i].len, 3, K_MAP_FIXED, "xeno");
            how = "replacing what was there";
            if (r != 0)
                p = NULL;
        }
        if (p == (void *)win[i].at) {
            *(volatile uint32_t *)p = 0x1234567;
            *(volatile uint32_t *)((char *)p + win[i].len - 4) = 0x89abcde;
        }
        result(p == (void *)win[i].at, "%08lx +%07lx %-22s (flexible: 0x%x; used %s)", (unsigned long)win[i].at,
               (unsigned long)win[i].len, win[i].what, (unsigned)r, how);
    }
}

static void t_lowest(void)
{
    static const uintptr_t at[] = { 0x4000, 0x10000, 0x100000, 0x1e4000, 0x200000, 0x3fc000 };
    unsigned i;

    for (i = 0; i < sizeof(at) / sizeof(at[0]); i++) {
        void *p = (void *)at[i];
        int r = sceKernelMapNamedFlexibleMemory(&p, K_PAGE, 3, K_MAP_FIXED | K_MAP_NO_OVERWRITE, "xeno-l");

        scr_line("  one page at %07lx: 0x%x", (unsigned long)at[i], (unsigned)r);
    }
}

/* mov eax, [esp+...]-free test code: mov eax,0x1234 / ret */
static const unsigned char code[] = { 0xb8, 0x34, 0x12, 0x00, 0x00, 0xc3 };

static void run_code(void *p, const char *how)
{
    int r = ((int (*)(void))p)();

    result(r == 0x1234, "code runs at %p, %s", p, how);
}

static void t_exec_rwx(void)
{
    void *p = (void *)0x0a000000;
    int r = sceKernelMapNamedFlexibleMemory(&p, 0x100000, 7, K_MAP_FIXED | K_MAP_NO_OVERWRITE, "xeno-x");

    if (r != 0) {
        result(0, "flexible memory with read+write+execute: 0x%x", (unsigned)r);
        p = mmap((void *)0x0a000000, 0x100000, 7, K_MAP_PRIVATE | K_MAP_ANON | K_MAP_FIXED, -1, 0);
        if (p == (void *)-1) {
            result(0, "mmap with read+write+execute");
            return;
        }
    }
    memcpy(p, code, sizeof(code));
    run_code(p, r ? "mmap rwx" : "flexible rwx");
}

static void t_exec_protect(void)
{
    void *p = (void *)0x0b000000;
    int r = sceKernelMapNamedFlexibleMemory(&p, 0x100000, 3, K_MAP_FIXED | K_MAP_NO_OVERWRITE, "xeno-p");

    if (r != 0) {
        result(0, "map for mprotect: 0x%x", (unsigned)r);
        return;
    }
    memcpy(p, code, sizeof(code));
    r = sceKernelMprotect(p, 0x100000, 5);
    if (r != 0) {
        result(0, "mprotect to read+execute: 0x%x", (unsigned)r);
        r = sceKernelMprotect(p, 0x100000, 7);
        if (r != 0) {
            result(0, "mprotect to read+write+execute: 0x%x", (unsigned)r);
            return;
        }
    }
    run_code(p, "mprotect");
}

static void t_exec_jit(void)
{
    int (*jit_create)(int, size_t, int, int *) = kernel_sym("sceKernelJitCreateSharedMemory");
    int (*jit_alias)(int, int, int *) = kernel_sym("sceKernelJitCreateAliasOfSharedMemory");
    int fd = -1, wfd = -1, r, r2;
    void *x, *w;

    if (!jit_create || !jit_alias) {
        result(0, "JIT functions not found");
        return;
    }
    r = jit_create(0, 0x100000, 7, &fd);
    if (r != 0) {
        result(0, "JIT shared memory: 0x%x", (unsigned)r);
        return;
    }
    r2 = jit_alias(fd, 3, &wfd);
    x = mmap((void *)0x0c000000, 0x100000, 5, K_MAP_SHARED | K_MAP_FIXED, fd, 0);
    w = r2 == 0 ? mmap(NULL, 0x100000, 3, K_MAP_SHARED, wfd, 0) : (void *)-1;
    if (x == (void *)-1 || w == (void *)-1) {
        result(0, "JIT mapping: alias 0x%x, x %p, w %p", (unsigned)r2, x, w);
        return;
    }
    memcpy(w, code, sizeof(code));
    run_code(x, "JIT memory");
}

/* ---- threads on low stacks, our own context switch ---- */

static void *low_thread(void *arg)
{
    int local = 7;

    *(uintptr_t *)arg = (uintptr_t)&local;
    return NULL;
}

static void t_thread(void)
{
    pthread_attr_t a;
    pthread_t t;
    uintptr_t where = 0;
    int r, s;

    pthread_attr_init(&a);
    s = pthread_attr_setstack(&a, (void *)0x20000000, 0x400000);
    r = pthread_create(&t, &a, low_thread, &where);
    if (r == 0)
        pthread_join(t, NULL);
    result(s == 0 && r == 0 && where >= 0x20000000 && where < 0x20400000,
           "thread with its stack at 0x20000000 (setstack %d, create %d, ran at %lx)", s, r, (unsigned long)where);
}

static void *sw_save, *sw_new;
static volatile uintptr_t sw_ran;
void sw_switch(void **save, void *to);
__asm__(".text\n.globl sw_switch\nsw_switch:\n"
        "push %rbp\npush %rbx\npush %r12\npush %r13\npush %r14\npush %r15\n"
        "mov %rsp,(%rdi)\nmov %rsi,%rsp\n"
        "pop %r15\npop %r14\npop %r13\npop %r12\npop %rbx\npop %rbp\nret\n");

static void sw_entry(void)
{
    int local;

    sw_ran = (uintptr_t)&local;
    usleep(1000);                       /* a system call on the switched stack */
    sw_switch(&sw_new, sw_save);
}

static void t_switch(void)
{
    uintptr_t *sp = (uintptr_t *)0x20600000;

    *--sp = 0;
    *--sp = (uintptr_t)sw_entry;
    sp -= 6;
    memset(sp, 0, 48);
    sw_switch(&sw_save, sp);
    result(sw_ran >= 0x20400000 && sw_ran < 0x20600000, "context switch onto a low stack (ran at %lx)",
           (unsigned long)sw_ran);
}

/* ---- float traps: can a handler see and change the registers? ---- */

extern char trap_ip[], trap_next[], gp_ip[], gp_next[], tf_next[];
float do_trap(float a, float b);
int do_gp(const void *p);
int do_tf(void);
__asm__(".text\n.globl do_trap\ndo_trap:\npush %r12\nmovabs $0x1212343456567878,%r12\n"
        "movq %r12,%xmm5\npunpcklqdq %xmm5,%xmm5\n.globl trap_ip\ntrap_ip: divss %xmm1,%xmm0\n"
        ".globl trap_next\ntrap_next: pop %r12\nret\n"
        ".globl do_gp\ndo_gp:\nxor %eax,%eax\n.globl gp_ip\ngp_ip: movaps (%rdi),%xmm0\n"
        "mov $1,%eax\n.globl gp_next\ngp_next: ret\n"
        ".globl do_tf\ndo_tf:\npushfq\norq $0x100,(%rsp)\npopfq\nnop\n.globl tf_next\ntf_next: nop\nmov $1,%eax\nret\n");

static void *h_jmp[5];
int k_sigprocmask(int how, const uint32_t *set, uint32_t *old) __asm__("sigprocmask");
static volatile int h_trapno; static volatile int h_sig, h_rip, h_r12, h_xmm5, h_n, h_mx;
static uint32_t h_ctx[0x180];
static uintptr_t h_want, h_goto;

static void handler(int sig, void *ctx)
{
    uint32_t mx = 0x1f80;
    unsigned char *c = ctx;
    int i;

    __asm__ volatile("ldmxcsr %0" : : "m"(mx));
    h_sig = sig;
    memcpy((void *)&h_trapno, c + 0xc0, 4);
    h_n++;
    if (h_n > 3)                        /* the changes are ignored: leave without returning */
        __builtin_longjmp(h_jmp, 1);
    memcpy(h_ctx, ctx, sizeof(h_ctx));
    for (i = 0; i < 0x5f0; i += 4) {
        uint64_t q;

        memcpy(&q, c + i, 8);
        if (i % 8 == 0 && q == h_want) {        /* the fault address may hold it too: rip is followed by cs */
            uint64_t cs;

            memcpy(&cs, c + i + 8, 8);
            if (i == 0xe0 || (h_rip < 0 && (cs & 0xffff) < 0x100 && (cs & 3) == 3))
                h_rip = i;                      /* 0xe0: FreeBSD's layout, 16 bytes of mask + 48 more first */
        }
        if (q == 0x1212343456567878ull) {
            if (h_r12 < 0)
                h_r12 = i;
            else if (h_xmm5 < 0 && i < 0x480)
                h_xmm5 = i;
        }
    }
    if (h_rip >= 0 && h_goto)
        memcpy(c + h_rip, &h_goto, 8);
    if (sig == K_SIGTRAP && h_rip >= 0) {       /* rflags follow rip and cs: stop stepping */
        uint64_t fl;

        memcpy(&fl, c + h_rip + 16, 8);
        fl &= ~0x100ull;
        memcpy(c + h_rip + 16, &fl, 8);
    }
    if (h_xmm5 >= 0) {                  /* xmm0 = 42, exceptions masked */
        float f = 42.0f;
        int mxoff = h_xmm5 - 5 * 16 - 160 + 24;

        memcpy(c + h_xmm5 - 5 * 16, &f, 4);
        memcpy((void *)&h_mx, c + mxoff, 4);
        memcpy(c + mxoff, &mx, 4);
    }
}

static void h_reset(uintptr_t want, uintptr_t go)
{
    h_sig = h_n = 0;
    h_rip = h_r12 = h_xmm5 = -1;
    h_want = want;
    h_goto = go;
}

static void dump_ctx(void)
{
    char s[120];
    int i, j;

    for (i = 0; i < 0x180; i += 8) {
        int n = snprintf(s, sizeof(s), "  ctx+%03x", i * 4);

        for (j = 0; j < 8; j++)
            n += snprintf(s + n, sizeof(s) - n, " %08x", h_ctx[i + j]);
        if (log_dir()) {                /* to the file only: too long for the screen */
            char p[128];
            FILE *f;

            snprintf(p, sizeof(p), "%s/probe-context.txt", log_dir());
            f = fopen(p, "a");
            if (f) {
                fprintf(f, "%s\n", s);
                fclose(f);
            }
        }
    }
}

static void unblock(void)
{
    uint32_t none[4] = { 0, 0, 0, 0 };

    k_sigprocmask(3, none, NULL);       /* SIG_SETMASK */
}

static void fpe_run(int r, const char *how)
{
    uint32_t mx = 0x1f80 & ~0x280u, def = 0x1f80;       /* invalid and divide by zero unmasked */
    float f;

    result(r == 0, "install handler for SIGFPE with %s: 0x%x", how, (unsigned)r);
    if (r != 0)
        return;
    h_reset((uintptr_t)trap_ip, (uintptr_t)trap_next);
    __asm__ volatile("ldmxcsr %0" : : "m"(mx));
    f = __builtin_setjmp(h_jmp) ? -1.0f : do_trap(1.0f, 0.0f);
    __asm__ volatile("ldmxcsr %0" : : "m"(def));
    unblock();
    dump_ctx();
    result(h_n == 1 && f == 42.0f, "divide-by-zero trap: %d call(s), result %g (42 = the handler's change took effect)",
           h_n, f);
    scr_line("  context: rip +0x%x, r12 +0x%x, xmm5 +0x%x, mxcsr %x, trap number %d", h_rip, h_r12, h_xmm5, h_mx, h_trapno);
}

static void t_fpe(void)
{
    fpe_run(sceKernelInstallExceptionHandler(K_SIGFPE, handler), "sceKernelInstallExceptionHandler");
    sceKernelRemoveExceptionHandler(K_SIGFPE);
}

static void raw_handler(int sig, void *info, void *ctx) { handler(sig, ctx); }

static void t_fpe_raw(void)
{
    struct { void *fn; int flags; uint32_t mask[4]; } sa = { raw_handler, 0x40, { 0 } };   /* SA_SIGINFO */
    int (*act)(int, const void *, void *) = kernel_sym("sigaction");

    if (!act)
        act = kernel_sym("_sigaction");
    if (!act) {
        result(0, "sigaction not found");
        return;
    }
    fpe_run(act(K_SIGFPE, &sa, NULL), "sigaction");
}

static void t_segv(void)
{
    static char buf[64] __attribute__((aligned(16)));
    int a = sceKernelInstallExceptionHandler(K_SIGSEGV, handler);
    int b = sceKernelInstallExceptionHandler(K_SIGBUS, handler), r;

    result(a == 0 && b == 0, "install handlers for SIGSEGV 0x%x, SIGBUS 0x%x", (unsigned)a, (unsigned)b);
    if (a != 0 && b != 0)
        return;
    h_reset((uintptr_t)gp_ip, (uintptr_t)gp_next);
    r = __builtin_setjmp(h_jmp) ? 2 : do_gp(buf + 4);
    unblock();
    result(h_n == 1 && r == 0, "misaligned 16-byte load: signal %d, trap number %d, resumed after it", h_sig, h_trapno);
}

static void t_trap(void)
{
    int a = sceKernelInstallExceptionHandler(K_SIGTRAP, handler), r;

    result(a == 0, "install handler for SIGTRAP: 0x%x", (unsigned)a);
    if (a != 0)
        return;
    h_reset((uintptr_t)tf_next, 0);
    r = __builtin_setjmp(h_jmp) ? 2 : do_tf();
    unblock();
    result(h_n == 1 && r == 1, "single step: %d trap(s), rip +0x%x", h_n, h_rip);
}

/* ---- speed ---- */

static volatile float sink;

static void *burn(void *arg)
{
    float a = 1.0f, b = 1.0001f;
    unsigned x = 1;
    int i;

    for (i = 0; i < 20000000; i++) {
        a = a * b + 0.5f;
        x = x * 1664525u + 1013904223u;
        if (x & 0x10000)
            a -= (float)(x & 255);
    }
    sink = a;
    (void)arg;
    return NULL;
}

static double now(void)
{
    struct timespec t;

    clock_gettime(4, &t);               /* CLOCK_MONOTONIC of the PS4's kernel; the header's 1 is CPU time */
    return t.tv_sec + t.tv_nsec * 1e-9;
}

static void t_speed(void)
{
    double t0 = now(), one;
    int n, i;

    burn(NULL);
    one = now() - t0;
    scr_line("  one thread: %.3f s", one);
    for (n = 7; n <= 15; n++) {         /* 7: as created; 8 + k: k + 1 threads, one per core */
        pthread_t t[8];
        int pin = n >= 8, k = pin ? n - 7 : 7, bad = 0;

        t0 = now();
        for (i = 0; i < k; i++) {
            pthread_attr_t a;

            pthread_attr_init(&a);
            if (pin)
                bad |= scePthreadAttrSetaffinity((OrbisPthreadAttr *)&a, 1u << i);
            bad |= pthread_create(&t[i], &a, burn, NULL);
        }
        for (i = 0; i < k; i++)
            pthread_join(t[i], NULL);
        scr_line("  %d threads%s: %.3f s (%.1f cores' worth)%s", k, pin ? ", one per core" : "", now() - t0,
                 k * one / (now() - t0), bad ? " - setting the core failed" : "");
    }
}

/* ---- sound, controller, modules ---- */

static void t_audio(void)
{
    static int16_t s[256 * 2];
    int r = sceAudioOutInit(), h = sceAudioOutOpen(ORBIS_USER_SERVICE_USER_ID_SYSTEM, ORBIS_AUDIO_OUT_PORT_TYPE_MAIN, 0,
                                                   256, 48000, ORBIS_AUDIO_OUT_PARAM_FORMAT_S16_STEREO);
    int i, n, out = 0;

    result(h > 0, "open sound: init 0x%x, handle 0x%x", (unsigned)r, (unsigned)h);
    if (h <= 0)
        return;
    for (n = 0; n < 190; n++) {         /* a one-second 440 Hz-ish tone */
        for (i = 0; i < 256; i++)
            s[2 * i] = s[2 * i + 1] = (n * 256 + i) % 109 < 54 ? 2500 : -2500;
        out = sceAudioOutOutput(h, s);
    }
    sceAudioOutOutput(h, NULL);
    sceAudioOutClose(h);
    result(out >= 0, "played a one-second tone (0x%x): did you hear it?", (unsigned)out);
}

static int pad_handle = -1;

static void t_pad(void)
{
    OrbisPadData d;
    int r = scePadInit(), s;

    pad_handle = scePadOpen(scr_user, 0, 0, NULL);
    memset(&d, 0, sizeof(d));
    s = pad_handle >= 0 ? scePadReadState(pad_handle, &d) : -1;
    result(pad_handle >= 0 && s == 0, "controller: init 0x%x, handle 0x%x, read 0x%x, sticks %d %d %d %d", (unsigned)r,
           (unsigned)pad_handle, (unsigned)s, d.leftStick.x, d.leftStick.y, d.rightStick.x, d.rightStick.y);
}

static void t_modules(void)
{
    static const char *const m[] = { "/system/common/lib/libScePigletv2VSH.sprx", "/system/common/lib/libSceShaccVSH.sprx",
                                     "/system_ex/common_ex/lib/libScePigletv2VSH.sprx",
                                     "/data/piglet/libSceShaccVSH.sprx", "/data/piglet/piglet.sprx" };
    unsigned i;

    for (i = 0; i < sizeof(m) / sizeof(m[0]); i++) {
        struct stat st;

        scr_line("  %-52s %s", m[i], stat(m[i], &st) == 0 ? "present" : "not there");
    }
}

static const struct { int id; const char *what; void (*fn)(void); } tests[] = {
    { 1, "console and addresses", t_info },
    { 2, "memory map below 8 GB", t_map },
    { 3, "folders", t_paths },
    { 4, "fixed addresses the game needs", t_windows },
    { 18, "lowest usable address", t_lowest },
    { 5, "running code from low memory: read+write+execute", t_exec_rwx },
    { 6, "running code from low memory: mprotect", t_exec_protect },
    { 7, "running code from low memory: JIT", t_exec_jit },
    { 8, "thread on a low stack", t_thread },
    { 9, "context switch", t_switch },
    { 10, "float trap handler", t_fpe },
    { 17, "float trap handler, second method", t_fpe_raw },
    { 11, "misaligned access handler", t_segv },
    { 12, "single step handler", t_trap },
    { 13, "graphics modules", t_modules },
    { 14, "controller", t_pad },
    { 15, "sound", t_audio },
    { 16, "processor speed", t_speed },
};

int main(void)
{
    unsigned i;
    int have;

    scr_open();
    have = log_open("probe.txt");
    state_read();
    scr_color(C_HEAD);
    scr_line("XenoProbe 4 - checks this PS4 for the Xenosaga port. It changes nothing on the console.");
    if (have == 0)
        scr_line("Results are saved in %s/probe.txt", log_dir());
    else
        scr_line("No folder is writable: please photograph the screen.");
    for (i = 0; i < sizeof(tests) / sizeof(tests[0]); i++) {
        if (!begin(tests[i].id, tests[i].what))
            continue;
        tests[i].fn();
        end(tests[i].id);
    }
    scr_color(C_HEAD);
    scr_line("PROBE DONE. Please photograph this screen%s. Close the app with the PS button.",
             have == 0 ? ", or copy the file named at the top" : "");
    for (;;)
        sceKernelUsleep(1000000);
}
