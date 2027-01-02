/* pc_ipu.c: the game's movies */
#ifndef PC_IPU_H
#define PC_IPU_H
#include <stddef.h>
#include <stdint.h>

int pc_ipu_picture(const uint8_t *src, size_t size, size_t *pos, int w, int h, uint8_t *rgba);

/* the full-screen movies: MPEG-2 video in a program stream; read gives its next bytes, 0 at the end */
typedef struct PcMpeg2 PcMpeg2;
PcMpeg2 *pc_mpeg2_open(int (*read)(void *ctx, uint8_t *dst, int n), void *ctx);        /* NULL: not one */
void pc_mpeg2_size(const PcMpeg2 *m, int *w, int *h, double *fps);
int pc_mpeg2_picture(PcMpeg2 *m, uint8_t *rgba);
void pc_mpeg2_close(PcMpeg2 *m);

#endif
