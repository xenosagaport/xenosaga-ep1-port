/* PS4 build: the two Linux calls the platform layer makes directly (runtime.c). */
#ifndef PS4_SYSCALL_H
#define PS4_SYSCALL_H
#define SYS_gettid 1
#define SYS_futex 2
long syscall(long, ...);
#endif
