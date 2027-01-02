/*
 * PS4 loader and probe: a text screen and a log file.
 *
 * The screen is a pair of linear 1280x720 frame buffers in direct memory,
 * drawn by the CPU (the console scales them to the TV mode).
 */
#include <orbis/UserService.h>
#include <orbis/VideoOut.h>
#include <orbis/libkernel.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "ps4_boot.h"
#include "runtime.h"
#include "font.inc"

#define W FB_W
#define H FB_H
#define NFB SCR_NFB
#define COLS 126
#define ROWS 34

int scr_video = -1;
int32_t scr_user;
static uint32_t *fb[NFB];
static int fb_cur;
static struct { char s[COLS + 1]; uint32_t c; } text[ROWS];
static int rows;
static uint32_t color = C_TEXT;
static FILE *logf;
static char logdir[64];

static int open_screen(void)
{
    OrbisVideoOutBufferAttribute attr;
    size_t each = (W * H * 4 + 0xffff) & ~(size_t)0xffff, size = (each * NFB + 0x1fffff) & ~(size_t)0x1fffff;
    off_t phys = 0;
    void *mem = NULL;
    void *bufs[NFB];
    int i;

    sceUserServiceInitialize(NULL);
    sceUserServiceGetInitialUser(&scr_user);
    scr_video = sceVideoOutOpen(ORBIS_VIDEO_USER_MAIN, ORBIS_VIDEO_OUT_BUS_MAIN, 0, NULL);
    if (scr_video < 0)
        return -1;
    if (sceKernelAllocateDirectMemory(0, sceKernelGetDirectMemorySize(), size, 0x200000, 3, &phys) < 0 ||
        sceKernelMapDirectMemory(&mem, size, 0x33, 0, phys, 0x200000) < 0)
        return -1;
    for (i = 0; i < NFB; i++)
        bufs[i] = fb[i] = (uint32_t *)((char *)mem + each * i);
    memset(&attr, 0, sizeof(attr));
    sceVideoOutSetBufferAttribute(&attr, 0x80000000, ORBIS_VIDEO_OUT_TILING_MODE_LINEAR, 0, W, H, W);
    if (sceVideoOutRegisterBuffers(scr_video, 0, bufs, NFB, &attr) < 0) {
        fb[0] = NULL;
        return -1;
    }
    sceVideoOutSetFlipRate(scr_video, 0);
    return 0;
}

int scr_open(void)
{
    int r;

    setvbuf(stdout, NULL, _IONBF, 0);
    r = open_screen();
    scr_flush();
    return r;
}

uint32_t *scr_back(void) { return fb[0] ? fb[fb_cur] : NULL; }

/* Shows the back buffer at the next vertical blank. Three buffers: one shown,
 * one waiting, one to draw into, so this waits only when two flips queue up. */
void scr_present(void)
{
    int i;

    if (!fb[0])
        return;
    for (i = 0; i < 40 && sceVideoOutIsFlipPending(scr_video) > 1; i++)
        sceKernelUsleep(500);
    sceVideoOutSubmitFlip(scr_video, fb_cur, ORBIS_VIDEO_OUT_FLIP_VSYNC, 0);
    fb_cur = (fb_cur + 1) % NFB;
}

void scr_color(uint32_t rgb) { color = rgb; }

void scr_text_on(uint32_t *p, int w, int h, int px, int py, const char *s, uint32_t rgb)
{
    int x, y;

    for (; *s; s++, px += 10) {
        int c = (unsigned char)*s;

        if (c <= 0x20 || c > 0x7e || px + 10 > w || py + 20 > h)
            continue;
        for (y = 0; y < 20; y++)
            for (x = 0; x < 10; x++)
                if (font10x20[c - 0x20][y] >> x & 1)
                    p[(py + y) * w + px + x] = 0xff000000u | rgb;
    }
}

void scr_text(uint32_t *p, int px, int py, const char *s, uint32_t rgb) { scr_text_on(p, W, H, px, py, s, rgb); }

static int held;

void scr_clear(void) { rows = 0; }

void scr_hold(int on)
{
    held = on;
    if (!on)
        scr_flush();
}

void scr_flush(void)
{
    uint32_t *p = scr_back();
    int r, i;

    if (!p)
        return;
    for (i = 0; i < W * H; i++)
        p[i] = 0xff101018;
    for (r = 0; r < rows; r++)
        scr_text(p, 10, 20 + r * 20, text[r].s, text[r].c);
    scr_present();
}

void scr_line(const char *fmt, ...)
{
    char s[512];
    va_list ap;
    size_t n, off;

    va_start(ap, fmt);
    vsnprintf(s, sizeof(s), fmt, ap);
    va_end(ap);
    if (!held)
        printf("XPS4 %s\n", s);
    if (logf && !held) {
        fprintf(logf, "%s\n", s);
        fflush(logf);
        fsync(fileno(logf));
    }
    n = strlen(s);
    off = 0;
    do {
        if (rows == ROWS)
            memmove(text, text + 1, sizeof(text[0]) * --rows);
        snprintf(text[rows].s, sizeof(text[rows].s), "%s%s", off ? "    " : "", s + off);
        text[rows++].c = color;
        off += off ? COLS - 4 : COLS;
    } while (off < n);
    if (!held)
        scr_flush();
}

int log_open(const char *name)
{
    static const char *const dirs[] = { "/data/xenosaga", "/mnt/usb0/xenosaga", "/mnt/usb1/xenosaga",
                                        "/user/data/xenosaga", "/download0", "/temp0" };
    char path[160];
    unsigned i;

    for (i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
        sceKernelMkdir(dirs[i], 0777);
        snprintf(path, sizeof(path), "%s/%s", dirs[i], name);
        logf = fopen(path, "a");
        if (logf) {
            snprintf(logdir, sizeof(logdir), "%s", dirs[i]);
            return 0;
        }
    }
    return -1;
}

const char *log_dir(void) { return logdir[0] ? logdir : NULL; }
