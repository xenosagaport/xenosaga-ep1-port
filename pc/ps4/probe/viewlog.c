/*
 * XenoLog: shows the text files the Xenosaga app and XenoProbe wrote on this
 * PS4, for a photo. It only reads: no game, no memory tricks, nothing written.
 */
#include <fcntl.h>
#include <orbis/Pad.h>
#include <orbis/libkernel.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "../loader/ps4_boot.h"
#include "../loader/runtime.h"

#define PAGE 28
#define WIDTH 122
#define MAXROWS 20000

static char buf[4 << 20];
static const char *rowp[MAXROWS];
static int rowl[MAXROWS], nrows;

static int load(const char *path)
{
    int fd = open(path, O_RDONLY), n = 0, r, i, from = 0;

    nrows = 0;
    if (fd < 0)
        return -1;
    while (n < (int)sizeof(buf) && (r = (int)read(fd, buf + n, sizeof(buf) - n)) > 0)
        n += r;
    close(fd);
    for (i = 0; i <= n && nrows < MAXROWS; i++)
        if (i == n || buf[i] == '\n' || i - from == WIDTH) {
            if (i > from || i < n) {
                rowp[nrows] = buf + from;
                rowl[nrows++] = i - from;
            }
            from = i < n && buf[i] == '\n' ? i + 1 : i;
        }
    return n;
}

int main(void)
{
    static const char *const file[] = { "/data/xenosaga/xenosaga1.log", "/data/xenosaga/probe.txt", "/data/xenosaga/loader.log" };
    int pad, f = 0, page = -1, pages, size = load(file[0]), i;
    uint32_t was = ~0u, now, hit;
    OrbisPadData d;

    scr_open();
    scePadInit();
    pad = scePadOpen(scr_user, 0, 0, NULL);
    for (;;) {
        pages = nrows ? (nrows + PAGE - 1) / PAGE : 1;
        if (page < 0 || page >= pages)
            page = pages - 1;           /* the end is the interesting part */
        scr_hold(1);
        scr_clear();
        scr_color(C_HEAD);
        scr_line("%s   page %d of %d   %d bytes", file[f], page + 1, pages, size);
        scr_color(C_TEXT);
        if (size <= 0)
            scr_line("%s", size < 0 ? "This file is not there." : "This file is empty.");
        for (i = page * PAGE; i < nrows && i < (page + 1) * PAGE; i++)
            scr_line("%.*s", rowl[i], rowp[i]);
        scr_color(C_GOOD);
        scr_line("Left/Right: page   Square: next file   This app only reads. Close it with the PS button.");
        scr_hold(0);
        do {
            sceKernelUsleep(16000);
            now = pad >= 0 && scePadReadState(pad, &d) == 0 ? d.buttons : 0;
            hit = now & ~was;
            was = now;
        } while (!(hit & (ORBIS_PAD_BUTTON_LEFT | ORBIS_PAD_BUTTON_RIGHT | ORBIS_PAD_BUTTON_SQUARE)));
        if (hit & ORBIS_PAD_BUTTON_LEFT)
            page = page > 0 ? page - 1 : 0;
        else if (hit & ORBIS_PAD_BUTTON_RIGHT)
            page = page + 1 < pages ? page + 1 : page;
        else {
            f = (f + 1) % 3;
            size = load(file[f]);
            page = -1;
        }
    }
}
