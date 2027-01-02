/*
 * PS4 loader: the system functions whose Linux form the image expects.
 *
 * build.py points an import at ps4_<name> here when this file defines it, and
 * at the C library or kernel otherwise. Needed because the toolchain's musl
 * headers carry Linux constants while the kernel is FreeBSD (clock ids, map
 * flags), because game threads need stacks and memory below 2 GB, and because
 * a PS4 process cannot start other programs.
 */
#include <errno.h>
#include <orbis/libkernel.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "ps4_boot.h"
#include "../include/ps4_compat.h"
#include "runtime.h"

int sceKernelInstallExceptionHandler(int sig, void (*fn)(int, void *));
int sceKernelRemoveExceptionHandler(int sig);
int k_munmap(void *, size_t) __asm__("munmap");

/* ---- the log ---- */

#undef stderr
FILE *ps4_stderr, *ps4_stdout;
static char log_path[200];

void rt_log_init(void)
{
    ps4_stderr = stderr;
    ps4_stdout = stdout;
}
#define stderr ps4_stderr

/* written to the disk every second: what led to a crash must survive it */
static void *log_sync(void *arg)
{
    unsigned tick = 0;

    for (;;) {
        sceKernelUsleep(1000000);
        if (tick++ % 10 == 5) {
            size_t left = 0;

            sceKernelAvailableFlexibleMemorySize((size_t)(uintptr_t)&left);
            fprintf(stderr, "[ps4] memory left: %zu MB\n", left >> 20);
        }
        fflush(ps4_stderr);
        fsync(fileno(ps4_stderr));
    }
    return arg;
}

void rt_log_sync(void)
{
    fflush(ps4_stderr);
    fsync(fileno(ps4_stderr));
}

void rt_mark(const char *path, int on)
{
    FILE *f;

    if (!on) {
        remove(path);
        return;
    }
    f = fopen(path, "w");
    if (!f)
        return;
    fputs("HD pictures were starting. If this file stays, they stopped the app: the next start leaves them out.\n", f);
    fflush(f);
    fsync(fileno(f));
    fclose(f);
}

void rt_log_open(const char *path)
{
    FILE *f = fopen(path, "w");
    pthread_t t;

    if (!f)
        return;
    setvbuf(f, NULL, _IOLBF, 0);
    ps4_stderr = ps4_stdout = f;
    snprintf(log_path, sizeof(log_path), "%s", path);
    if (pthread_create(&t, NULL, log_sync, NULL) == 0)
        pthread_detach(t);
}

/* the last lines of the log on the screen, so that a photo shows them */
static void log_tail(int lines)
{
    static char b[16384];
    FILE *f = log_path[0] ? fopen(log_path, "r") : NULL;
    char *s, *e;
    size_t n;
    int k = 0;

    if (!f)
        return;
    fseek(f, 0, SEEK_END);
    fseek(f, ftell(f) > (long)sizeof(b) - 1 ? -(long)(sizeof(b) - 1) : -ftell(f), SEEK_END);
    n = fread(b, 1, sizeof(b) - 1, f);
    fclose(f);
    b[n] = 0;
    for (s = b + n; s > b && k <= lines; s--)
        k += s[-1] == '\n';
    for (s = k > lines ? s + 1 : s; *s; s = e + 1) {
        e = strchr(s, '\n');
        if (e)
            *e = 0;
        scr_line("%.120s", s);
        if (!e)
            break;
    }
}

/* ---- memory at fixed and at low addresses ---- */

/* New memory must read as zero (the image's variables, calloc, the port's own
 * mmap calls). Nothing promises that on a PS4, and the emulator cannot tell.
 * PS4_DIRTY builds (build.py --dirty) fill it with rubbish instead. */
static void fresh(void *p, size_t len)
{
#ifdef PS4_DIRTY
    memset(p, 0xa5, len);
#else
    memset(p, 0, len);
#endif
}

int rt_map_fixed(uintptr_t at, size_t len, int prot, int replace)
{
    void *p = (void *)at;
    int r = sceKernelMapNamedFlexibleMemory(&p, (len + K_PAGE - 1) & ~(size_t)(K_PAGE - 1), prot,
                                            K_MAP_FIXED | (replace ? 0 : K_MAP_NO_OVERWRITE), "xenosaga");

    if (r == 0 && p != (void *)at)
        r = -1;
    if (r == 0 && (prot & 2))
        fresh(p, len);
    return r;
}

/* Free address space the PS2 windows and the image leave below 2 GB. */
#define LOW_FROM 0x14000000u
#define LOW_TO 0x6f000000u
#define MAP_32BIT_FLAG 0x40

void *ps4_mmap(void *want, size_t len, int prot, int flags, int fd, off_t off)
{
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    static uintptr_t next = LOW_FROM;
    uintptr_t step;
    int tries;
    void *p = NULL;

    len = (len + K_PAGE - 1) & ~(size_t)(K_PAGE - 1);
    if (!(flags & MAP_32BIT_FLAG)) {
        if (sceKernelMapNamedFlexibleMemory(&p, len, prot, 0, "xenosaga") != 0)
            return (void *)-1;
        if (prot & 2)
            fresh(p, len);
        return p;
    }
    step = (len + 0x1ffff) & ~(uintptr_t)0xffff;        /* an unmapped gap after each block */
    pthread_mutex_lock(&lock);
    for (tries = 0; tries < 4096; tries++) {
        uintptr_t at = next;

        if (at + len > LOW_TO)
            at = LOW_FROM;
        next = at + step;
        if (rt_map_fixed(at, len, prot, 0) == 0) {
            pthread_mutex_unlock(&lock);
            return (void *)at;
        }
    }
    pthread_mutex_unlock(&lock);
    errno = ENOMEM;
    return (void *)-1;
}

int ps4_munmap(void *p, size_t len) { return k_munmap(p, (len + K_PAGE - 1) & ~(size_t)(K_PAGE - 1)); }
/* the image is mapped read+write+execute as a whole */
int ps4_mprotect(void *p, size_t len, int prot) { (void)p; (void)len; (void)prot; return 0; }

/* ---- time, processors ---- */

int ps4_clock_gettime(int id, struct timespec *t)
{
    static const int kernel_id[] = { 0, 4, 15, 14, 4, 0, 4, 4 };        /* Linux id -> FreeBSD id */

    rt_park();                          /* (every waiting loop of the game comes by here) */
    return clock_gettime(id >= 0 && id < 8 ? kernel_id[id] : id, t);
}

/* XenoProbe on a PS4 with firmware 12: a thread can be put on cores 0-5 only,
 * though all 8 run threads that were not put anywhere. 7 gives 3 raster
 * workers (pc_gs.c: half), so 6 heavy threads in all. */
#define PS4_CPUS 7
#define PS4_PIN 6

long ps4_sysconf(int name)
{
    return name == _SC_PAGESIZE ? (long)K_PAGE : name == _SC_NPROCESSORS_ONLN ? PS4_CPUS : -1;
}

int ps4_sched_getaffinity(int pid, size_t n, void *set) { (void)pid; (void)n; (void)set; return -1; }

/* ---- threads ---- */

int set_affinity(OrbisPthread t, uint64_t mask) __asm__("scePthreadSetaffinity");      /* (void in the header) */
static uint64_t first_cores;            /* what the program was started with */

int ps4_thread_role(int role, int k)
{
    static const char *const name[] = { "game", "device", "gif", "worker", "iop", "sound", "beat" };
    OrbisPthread self = scePthreadSelf();
    int core = role == THREAD_WORKER ? THREAD_WORKER + k : role, r;

    if (!first_cores)
        scePthreadGetaffinity(self, &first_cores);
    if (role >= THREAD_IOP) {           /* (left where the PS4 puts them, at the ordinary priority) */
        r = 0;
        core = -1;
    } else
        r = core < PS4_PIN ? set_affinity(self, 1u << core) : 0;
    fprintf(stderr, "[ps4] thread %s %d: core %d, result 0x%x (cores at start 0x%llx)\n", name[role], k, core, (unsigned)r,
            (unsigned long long)first_cores);
    return r;
}

int ps4_pthread_create(pthread_t *t, const pthread_attr_t *attr, void *(*fn)(void *), void *arg)
{
    pthread_attr_t own;
    int r;

    if (!attr) {
        pthread_attr_init(&own);
        pthread_attr_setstacksize(&own, 2u << 20);      /* the PS4's default is small */
        attr = &own;
    }
    /* as wide as the PS4 allows: a thread could start on its creator's one core otherwise */
    if (!first_cores)
        scePthreadGetaffinity(scePthreadSelf(), &first_cores);
    if (scePthreadAttrSetaffinity((OrbisPthreadAttr *)attr, first_cores) != 0)
        scePthreadAttrSetaffinity((OrbisPthreadAttr *)attr, (1u << PS4_PIN) - 1);
    r = pthread_create(t, attr, fn, arg);
    if (attr == &own)
        pthread_attr_destroy(&own);
    return r;
}

/* Thread-local variables of the image (built with -femulated-tls). Their
 * storage is a thread-local block of this program, so a lookup is an index
 * check and an addition. */
#define TLS_BYTES 16384
#define TLS_VARS 64
struct emutls { size_t size, align; uintptr_t slot; const void *init; };
static __thread struct { uint8_t ready[TLS_VARS]; uint8_t data[TLS_BYTES] __attribute__((aligned(32))); } tls;

void *ps4___emutls_get_address(struct emutls *v)
{
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    static unsigned vars, bytes = 32;
    uintptr_t slot = __atomic_load_n(&v->slot, __ATOMIC_ACQUIRE);
    uint8_t *p;

    if (__builtin_expect(!slot, 0)) {
        pthread_mutex_lock(&lock);
        if (!v->slot) {
            unsigned at = (bytes + (unsigned)v->align - 1) & ~((unsigned)v->align - 1);

            if (vars == TLS_VARS || at + v->size > TLS_BYTES)
                rt_fatal("Out of thread-local memory", "%u variables, %u bytes", vars, bytes);
            bytes = at + (unsigned)v->size;
            __atomic_store_n(&v->slot, (uintptr_t)at << 8 | vars++, __ATOMIC_RELEASE);
        }
        slot = v->slot;
        pthread_mutex_unlock(&lock);
    }
    p = tls.data + (slot >> 8);
    if (__builtin_expect(!tls.ready[slot & 0xff], 0)) {
        tls.ready[slot & 0xff] = 1;
        if (v->init)
            memcpy(p, v->init, v->size);
    }
    return p;
}

/* ---- the two direct Linux system calls ---- */

static struct { pthread_mutex_t m; pthread_cond_t c; } fut[16];

long ps4_syscall(long n, ...)
{
    va_list ap;
    volatile unsigned *addr;
    unsigned op, val, i;

    if (n == 1)                         /* SYS_gettid */
        return scePthreadGetthreadid();
    va_start(ap, n);
    addr = va_arg(ap, volatile unsigned *);
    op = va_arg(ap, unsigned);
    val = va_arg(ap, unsigned);
    va_end(ap);
    i = (unsigned)((uintptr_t)addr >> 6) & 15;
    pthread_mutex_lock(&fut[i].m);
    if (op == 128) {                    /* FUTEX_WAIT_PRIVATE: callers re-check in a loop */
        if (*addr == val)
            pthread_cond_wait(&fut[i].c, &fut[i].m);
    } else
        pthread_cond_broadcast(&fut[i].c);
    pthread_mutex_unlock(&fut[i].m);
    return 0;
}

long ps4_gettid(void) { return scePthreadGetthreadid(); }

/* ---- no other programs on a PS4 ---- */

int ps4_fork(void) { errno = ENOSYS; return -1; }
int ps4_execvp(const char *f, char *const a[]) { (void)f; (void)a; errno = ENOSYS; return -1; }
int ps4_execlp(const char *f, const char *a, ...) { (void)f; (void)a; errno = ENOSYS; return -1; }
int ps4_waitpid(int pid, int *st, int opt) { (void)pid; (void)st; (void)opt; errno = ECHILD; return -1; }

/* ---- signals: the kernel's exception handlers, with glibc's context ---- */

/* Offsets in the context the kernel passes (FreeBSD's ucontext_t with 48
 * bytes more before the registers; XenoProbe checks them on the console). */
enum { K_TRAPNO = 0xc0, K_ADDR = 0xc8, K_RIP = 0xe0 };
static struct sigaction acts[32];
static __thread struct { uint64_t rip, addr; int sig, trapno; } fault;

/* fault.S's stack frame */
struct rt_regs {
    uint64_t r15, r14, r13, r12, r11, r10, r9, r8, rdi, rsi, rbp, rbx, rdx, rcx, rax, rflags, rip;
};
_Static_assert(sizeof(struct rt_regs) == 17 * 8, "fault.S");
void rt_fault_entry(void);

/* In the kernel's handler: only note what happened and continue in fault.S. */
static void on_exception(int sig, void *kctx)
{
    unsigned char *c = kctx;
    uint64_t to = (uint64_t)(uintptr_t)rt_fault_entry;

    memcpy(&fault.rip, c + K_RIP, 8);
    memcpy(&fault.addr, c + K_ADDR, 8);
    memcpy(&fault.trapno, c + K_TRAPNO, 4);
    fault.sig = sig;
    memcpy(c + K_RIP, &to, 8);
}

/* The handler the game installed, with the registers in glibc's form. */
__attribute__((used)) void rt_fault(struct rt_regs *r, void *fx)
{
    const uint32_t ieee = 0x1f80;
    const int trapno = fault.trapno;
    /* a misaligned 16-byte move (trap 9) is SIGBUS on a PS4, SIGSEGV on Linux */
    const int sig = trapno == 9 && fault.sig == SIGBUS ? SIGSEGV : fault.sig;
    ucontext_t uc;
    siginfo_t si;
    greg_t *g = uc.uc_mcontext.gregs;

    __asm__ volatile("ldmxcsr %0" : : "m"(ieee));
    r->rip = fault.rip;
    memset(&uc, 0, sizeof(uc));
    memset(&si, 0, sizeof(si));
    si.si_signo = sig;
    si.si_addr = (void *)(uintptr_t)fault.addr;
    si.si_code = trapno == 12 ? 1 : SI_KERNEL;          /* 12: page fault, a real address */
#define EACH(X) X(R8, r8) X(R9, r9) X(R10, r10) X(R11, r11) X(R12, r12) X(R13, r13) X(R14, r14) X(R15, r15) \
    X(RDI, rdi) X(RSI, rsi) X(RBP, rbp) X(RBX, rbx) X(RDX, rdx) X(RAX, rax) X(RCX, rcx) X(RIP, rip) X(EFL, rflags)
#define GET(a, b) g[REG_##a] = (greg_t)r->b;
#define PUT(a, b) r->b = (uint64_t)g[REG_##a];
    EACH(GET)
    g[REG_RSP] = (greg_t)(uintptr_t)(&r->rip + 1) + 248;
    uc.uc_mcontext.fpregs = fx;
    if (sig > 0 && sig < 32) {
        struct sigaction a = acts[sig];

        if (a.sa_flags & SA_SIGINFO)
            a.sa_sigaction(sig, &si, &uc);
        else if (a.sa_handler != SIG_DFL && a.sa_handler != SIG_IGN)
            a.sa_handler(sig);
        else
            rt_fatal("The game stopped", "signal %d at %p, address %p", sig, (void *)r->rip, si.si_addr);
    }
    EACH(PUT)                       /* (a changed rsp is not supported; no handler does that) */
}

/* pc_fpu.c: may the instruction at p be read? Yes in the loader (with its C library). */
int ps4_code_readable(const void *p)
{
    extern char __text_start[] __attribute__((visibility("hidden"))), __eh_frame_start[] __attribute__((visibility("hidden")));

    return (const char *)p >= __text_start && (const char *)p < __eh_frame_start;
}

int ps4_sigaction(int sig, const struct sigaction *a, struct sigaction *old)
{
    int r = 0;

    if (sig <= 0 || sig >= 32)
        return -1;
    if (old)
        *old = acts[sig];
    if (!a)
        return 0;
    acts[sig] = *a;
    /* only processor faults reach a PS4 program */
    if (sig != SIGILL && sig != SIGFPE && sig != SIGBUS && sig != SIGSEGV)
        return -1;
    sceKernelRemoveExceptionHandler(sig);
    r = sceKernelInstallExceptionHandler(sig, on_exception);
    if (r != 0)
        fprintf(stderr, "[ps4] no handler for signal %d: 0x%x\n", sig, (unsigned)r);
    return r == 0 ? 0 : -1;
}

void (*ps4_signal(int sig, void (*fn)(int)))(int)
{
    struct sigaction a, old;

    memset(&a, 0, sizeof(a));
    a.sa_handler = fn;
    return ps4_sigaction(sig, &a, &old) == 0 ? old.sa_handler : SIG_ERR;
}

int ps4_sigaltstack(const stack_t *s, stack_t *o) { (void)s; (void)o; return 0; }
unsigned ps4_alarm(unsigned s) { (void)s; return 0; }
int ps4_setitimer(int w, const void *n, void *o) { (void)w; (void)n; (void)o; return -1; }

int ps4_raise(int sig)
{
    rt_fatal("The game stopped", "signal %d; the log file has the details", sig);
}

int ps4_kill(int pid, int sig) { (void)pid; return ps4_raise(sig); }

/* A PS4 app must not end by itself: the system counts that as a crash, and the
 * first run on a console that ended like this took the whole system down. So
 * every way out stops here and waits for the player to close the app. */
void ps4_exit(int code) { rt_fatal("The game has ended", "code %d%s", code, code == 3 ? ": every game thread was stuck waiting" : ""); }
void ps4__exit(int code) { ps4_exit(code); }

void ps4_abort(void) { rt_fatal("The game stopped", "abort; the log file has the details"); }

volatile int rt_stopped;

void rt_park(void)
{
    while (rt_stopped)
        sceKernelUsleep(1000000);
}

void rt_fatal(const char *title, const char *fmt, ...)
{
    char s[300];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(s, sizeof(s), fmt, ap);
    va_end(ap);
    if (__atomic_exchange_n(&rt_stopped, 1, __ATOMIC_SEQ_CST))      /* another thread is showing its reason */
        for (;;)
            sceKernelUsleep(1000000);
    fprintf(stderr, "[ps4] %s: %s\n", title, s);
    fflush(stderr);
    fsync(fileno(stderr));
    sceKernelUsleep(100000);            /* (the others have parked) */
    scr_clear();
    scr_color(C_BAD);
    scr_line("%s", title);
    scr_color(C_TEXT);
    scr_line("%s", s);
    scr_hold(1);
    scr_color(0x909090);
    log_tail(26);
    scr_color(C_HEAD);
    scr_line("Please photograph this screen.");
    scr_hold(0);
    for (;;)
        sceKernelUsleep(1000000);
}

__attribute__((constructor)) static void rt_init(void)
{
    int i;

    for (i = 0; i < 16; i++) {
        pthread_mutex_init(&fut[i].m, NULL);
        pthread_cond_init(&fut[i].c, NULL);
    }
}
