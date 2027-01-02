/*
 * PS4 build: signals for the game image and the loader, replacing the
 * toolchain's header (its sigaction has no usable sa_sigaction member and it
 * has no x86-64 register names).
 *
 * The register context has glibc's x86-64 names, so pc_fpu.c, pc_core.c and
 * pc_kernel.c work unchanged. runtime.c fills it from the PS4 kernel's
 * context around each handler call and writes the changes back.
 */
#ifndef PS4_SIGNAL_H
#define PS4_SIGNAL_H

#include <features.h>
#define __NEED_pid_t
#define __NEED_uid_t
#define __NEED_size_t
#define __NEED_time_t
#define __NEED_clock_t
#define __NEED_pthread_t
#define __NEED_sigset_t
#define __NEED_struct_timespec
#include <bits/alltypes.h>

typedef int sig_atomic_t;

/* FreeBSD numbers, as the PS4 kernel uses them */
#define SIGHUP 1
#define SIGINT 2
#define SIGQUIT 3
#define SIGILL 4
#define SIGTRAP 5
#define SIGABRT 6
#define SIGFPE 8
#define SIGKILL 9
#define SIGBUS 10
#define SIGSEGV 11
#define SIGPIPE 13
#define SIGALRM 14
#define SIGTERM 15
#define SIGCHLD 20
#define SIGPROF 27
#define SIGUSR1 30
#define SIGUSR2 31

#define SA_ONSTACK 1
#define SA_RESTART 2
#define SA_SIGINFO 0x40
#define SI_KERNEL 0x80                  /* a fault without an address (#GP) */

#define SIG_DFL ((void (*)(int))0)
#define SIG_IGN ((void (*)(int))1)
#define SIG_ERR ((void (*)(int))-1)
#define SIG_BLOCK 1
#define SIG_UNBLOCK 2
#define SIG_SETMASK 3

typedef struct {
    int si_signo, si_errno, si_code;
    void *si_addr;
} siginfo_t;

typedef struct {
    void *ss_sp;
    size_t ss_size;
    int ss_flags;
} stack_t;

struct sigaction {
    union {
        void (*sa_handler)(int);
        void (*sa_sigaction)(int, siginfo_t *, void *);
    } __h;
#define sa_handler __h.sa_handler
#define sa_sigaction __h.sa_sigaction
    sigset_t sa_mask;
    int sa_flags;
};

enum {
    REG_R8, REG_R9, REG_R10, REG_R11, REG_R12, REG_R13, REG_R14, REG_R15, REG_RDI, REG_RSI, REG_RBP,
    REG_RBX, REG_RDX, REG_RAX, REG_RCX, REG_RSP, REG_RIP, REG_EFL, PS4_NREG
};
typedef long long greg_t;

typedef struct ps4_ucontext {
    struct ps4_ucontext *uc_link;
    stack_t uc_stack;
    struct {
        greg_t gregs[PS4_NREG];
        void *fpregs;                   /* FXSAVE image */
    } uc_mcontext;
    sigset_t uc_sigmask;
} ucontext_t;

#ifdef __cplusplus
extern "C" {
#endif
int sigaction(int, const struct sigaction *, struct sigaction *);
void (*signal(int, void (*)(int)))(int);
int sigaltstack(const stack_t *, stack_t *);
int sigemptyset(sigset_t *);
int raise(int);
int kill(pid_t, int);
pid_t gettid(void);                     /* (glibc's unistd.h has it; pc_core.c logs it) */
/* only pc_disc.c's feeder for ffmpeg, which a PS4 cannot start, uses these */
static inline int sigaddset(sigset_t *s, int n) { (void)s; (void)n; return 0; }
static inline int pthread_sigmask(int h, const sigset_t *s, sigset_t *o) { (void)h; (void)s; (void)o; return 0; }
static inline int sigtimedwait(const sigset_t *s, siginfo_t *i, const struct timespec *t) { (void)s; (void)i; (void)t; return -1; }
#ifdef __cplusplus
}
#endif
#endif
