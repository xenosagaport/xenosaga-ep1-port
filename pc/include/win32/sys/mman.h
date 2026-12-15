/* PC port, Windows: the two uses of mmap/mprotect in pc/src. */
#ifndef PC_WIN32_MMAN_H
#define PC_WIN32_MMAN_H
#include <stddef.h>

#define PROT_READ 1
#define PROT_WRITE 2

int pc_win_mprotect(void *p, size_t n, int prot);      /* read + write only */
#define mprotect(p, n, prot) pc_win_mprotect(p, n, prot)

#endif
