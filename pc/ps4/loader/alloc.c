/*
 * PS4 loader: real locks around the C library's heap and files.
 *
 * In the toolchain's C library (musl) a thread that waits for the heap spins:
 * the function that should put it to sleep is empty. The PS4 runs a thread
 * until it waits or a more important one wants the core, so a spinning thread
 * can keep the lock's owner off its core for good. Its files are not locked
 * at all, and threads write into each other's log lines. build.py links with
 * --wrap for these functions, which also covers the C library's own calls;
 * here a waiting thread sleeps in the PS4's mutex.
 */
#include <pthread.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>

/* a wrapped function can call another one: the owner may lock again */
static struct lock { pthread_mutex_t m; pthread_t owner; int depth; } heap, files;

static void lock(struct lock *l)
{
    pthread_t self = pthread_self();

    if (__atomic_load_n(&l->owner, __ATOMIC_RELAXED) != self) {
        pthread_mutex_lock(&l->m);
        __atomic_store_n(&l->owner, self, __ATOMIC_RELAXED);
    }
    l->depth++;
}

static void unlock(struct lock *l)
{
    if (--l->depth == 0) {
        __atomic_store_n(&l->owner, (pthread_t)0, __ATOMIC_RELAXED);
        pthread_mutex_unlock(&l->m);
    }
}

#define LOCKED(m, type, call) { type r_; lock(&m); r_ = call; unlock(&m); return r_; }

void *__real_malloc(size_t), *__real_calloc(size_t, size_t), *__real_realloc(void *, size_t);
void __real_free(void *);
void *__wrap_malloc(size_t n) LOCKED(heap, void *, __real_malloc(n))
void *__wrap_calloc(size_t n, size_t k) LOCKED(heap, void *, __real_calloc(n, k))
void *__wrap_realloc(void *p, size_t n) LOCKED(heap, void *, __real_realloc(p, n))
void __wrap_free(void *p)
{
    lock(&heap);
    __real_free(p);
    unlock(&heap);
}

/* files: the log is written by every thread, and the list of open files is shared */
FILE *__real_fopen(const char *, const char *);
int __real_fclose(FILE *), __real_fflush(FILE *), __real_vfprintf(FILE *, const char *, va_list), __real_fputc(int, FILE *);
int __real_fputs(const char *, FILE *), __real_puts(const char *);
size_t __real_fwrite(const void *, size_t, size_t, FILE *);
FILE *__wrap_fopen(const char *p, const char *m) LOCKED(files, FILE *, __real_fopen(p, m))
int __wrap_fclose(FILE *f) LOCKED(files, int, __real_fclose(f))
int __wrap_fflush(FILE *f) LOCKED(files, int, __real_fflush(f))
int __wrap_vfprintf(FILE *f, const char *s, va_list a) LOCKED(files, int, __real_vfprintf(f, s, a))
int __wrap_fputc(int c, FILE *f) LOCKED(files, int, __real_fputc(c, f))
int __wrap_fputs(const char *s, FILE *f) LOCKED(files, int, __real_fputs(s, f))
int __wrap_puts(const char *s) LOCKED(files, int, __real_puts(s))
size_t __wrap_fwrite(const void *p, size_t s, size_t n, FILE *f) LOCKED(files, size_t, __real_fwrite(p, s, n, f))
int __wrap_fprintf(FILE *f, const char *s, ...)
{
    va_list a;
    int r;

    va_start(a, s);
    r = __wrap_vfprintf(f, s, a);
    va_end(a);
    return r;
}
int __wrap_vprintf(const char *s, va_list a) { return __wrap_vfprintf(stdout, s, a); }
int __wrap_printf(const char *s, ...)
{
    va_list a;
    int r;

    va_start(a, s);
    r = __wrap_vfprintf(stdout, s, a);
    va_end(a);
    return r;
}
