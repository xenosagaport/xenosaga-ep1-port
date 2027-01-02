/* Emulator test: six threads use the heap and the log at once. */
#include <orbis/libkernel.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../loader/ps4_boot.h"

static volatile int bad, done;
static void *go(void *arg)
{
    unsigned id = (unsigned)(size_t)arg, x = id * 7919 + 1, i, k;
    struct { unsigned char *p; size_t n; } s[64] = { 0 };

    for (i = 0; i < 150000; i++) {
        x = x * 1664525u + 1013904223u;
        k = x >> 26;
        if (s[k].p) {
            if (s[k].p[0] != (unsigned char)id || s[k].p[s[k].n - 1] != (unsigned char)id)
                bad++;
            free(s[k].p);
            s[k].p = NULL;
        } else {
            s[k].n = 1 + (x >> 8) % 3000;
            s[k].p = malloc(s[k].n);
            if (s[k].p)
                memset(s[k].p, (int)id, s[k].n);
            else
                bad++;
        }
    }
    __atomic_add_fetch(&done, 1, __ATOMIC_SEQ_CST);
    return NULL;
}

int main(void)
{
    pthread_t t;
    size_t i;

    scr_open();
    for (i = 1; i <= 6; i++)
        pthread_create(&t, NULL, go, (void *)i);
    for (i = 0; i < 100 && done < 6; i++)
        sceKernelUsleep(100000);
    scr_line("HEAPTEST threads finished %d of 6, damaged blocks %d", done, bad);
    for (;;)
        sceKernelUsleep(1000000);
}
