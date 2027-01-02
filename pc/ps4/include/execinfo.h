/* PS4 build: no unwinder in the image; crash logs list the faulting address only. */
#ifndef PS4_EXECINFO_H
#define PS4_EXECINFO_H
static inline int backtrace(void **frames, int n) { (void)frames; (void)n; return 0; }
#endif
