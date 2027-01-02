/*
 * PS4 loader: the start screen and the settings.
 *
 * The start screen shows for a moment; Square opens the settings, Triangle
 * the disc list (pick.c). The settings are kept in settings.txt next to the
 * saves and handed to the game as environment variables; a line in ep1.ini
 * for the same variable goes first, and the row then says so.
 */
#include <orbis/Pad.h>
#include <orbis/libkernel.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "ps4_boot.h"
#include "runtime.h"

typedef struct { int h; const uint8_t *px; const uint32_t *at; const uint8_t *w; } Font;
#include "uifont.inc"

#define BG_TOP 0x0b1626
#define BG_END 0x04070d
#define WHITE 0xffffff
#define SOFT 0xa8b8cc
#define DIM 0x66758a
#define ACCENT 0x5cc8ff
#define BAR 0x18395a
#define WARN 0xffc060
#define LEFT 120                        /* (TVs may cut the edges) */
#define RIGHT (FB_W - 120)

/* ---- drawing: into ordinary memory, the screen's own is slow to read ---- */

static uint32_t *pic;

static void box(int x, int y, int w, int h, uint32_t rgb)
{
    int i, k;

    for (k = y; k < y + h; k++)
        for (i = x; i < x + w; i++)
            pic[k * FB_W + i] = 0xff000000u | rgb;
}

static int width(const Font *f, const char *s)
{
    int w = 0;

    for (; *s; s++)
        w += *s > 0x20 && *s < 0x7f ? f->w[*s - 0x20] : f->w[0];
    return w;
}

/* text from x on; returns where it ends. Nothing is drawn past the right margin. */
static int text(const Font *f, int x, int y, const char *s, uint32_t rgb)
{
    for (; *s; s++) {
        int c = *s > 0x20 && *s < 0x7f ? *s - 0x20 : 0, w = f->w[c], i, k, b;
        const uint8_t *g = f->px + f->at[c];

        if (x + w > RIGHT + 20)
            break;
        for (k = 0; k < f->h; k++)
            for (i = 0; i < w; i++) {
                int a = (g[k * ((w + 1) / 2) + i / 2] >> (i & 1) * 4 & 15) * 17;
                uint32_t *p = &pic[(y + k) * FB_W + x + i], v = 0xff000000u;

                for (b = 0; b < 24; b += 8)
                    v |= (uint32_t)(((int)(*p >> b & 255) * (255 - a) + (int)(rgb >> b & 255) * a) / 255) << b;
                *p = v;
            }
        x += w;
    }
    return x;
}

static void clear(const char *title)
{
    int x, y, b;

    for (y = 0; y < FB_H; y++) {
        uint32_t v = 0xff000000u;

        for (b = 0; b < 24; b += 8)
            v |= (uint32_t)(((BG_TOP >> b & 255) * (FB_H - y) + (BG_END >> b & 255) * y) / FB_H) << b;
        for (x = 0; x < FB_W; x++)
            pic[y * FB_W + x] = v;
    }
    text(&ui_title, LEFT, 64, title, WHITE);
    box(LEFT, 122, RIGHT - LEFT, 2, ACCENT);
}

static void show(void)
{
    uint32_t *p = scr_back();

    if (p)
        memcpy(p, pic, (size_t)FB_W * FB_H * 4);
    scr_present();
}

/* button name and what it does, one after the other */
static void keys(const char *const *k, int y)
{
    int x = LEFT;

    for (; *k; k += 2) {
        x = text(&ui_text, x, y, k[0], ACCENT);
        x = text(&ui_text, x + 10, y, k[1], SOFT) + 36;
    }
}

/* (access() of the toolchain's C library says yes to everything) */
static int exists(const char *p)
{
    struct stat st;

    return stat(p, &st) == 0;
}

/* ---- the settings ---- */

enum { SHAPE, SHARP, HD, SPEED, NSET };
static struct Setting {
    const char *key, *label, *env;      /* in settings.txt; on the screen; the variable */
    int n, std, v, fixed;               /* number of values, standard, now; set by ep1.ini */
    const char *word[6], *name[6];      /* each value in the file and on the screen */
    const char *help[2];
} set[NSET] = {
    [SHAPE] = { "screen", "Screen", "XENO_PC_WIDESCREEN", 2, 1, 0, 0, { "original", "wide" }, { "Original (4:3)", "Widescreen (16:9)" },
                { "Widescreen fills the TV. Original is the shape the PS2 game had,", "with black bars at the sides." } },
    [SHARP] = { "sharpness", "Sharpness", "XENO_PC_GL_SCALE", 6, 1, 0, 0, { "1", "2", "3", "4", "5", "6" },
                { "Like the PS2 (1x)", "Sharp (2x)", "Sharper (3x)", "4x - PS4 Pro only", "5x - PS4 Pro only", "6x - PS4 Pro only" },
                { "How finely the picture is drawn. More is more work for the PS4:", "if a scene runs slowly, choose a lower one." } },
    [HD] = { "hd", "HD pictures", "XENO_PC_NO_TEXTURES", 2, 1, 0, 0, { "off", "on" }, { "Off", "On" },
             { "Redrawn, sharper surfaces and letters, from the file hdtex.pak.", "Off shows the original ones." } },
    [SPEED] = { "speed", "Show the speed", "PS4_SPEED", 2, 1, 0, 0, { "off", "on" }, { "Off", "On" },
                { "Small yellow text in the corner: pictures per second and game speed.", "" } },
};
static char file[200];
static int no_hd;                       /* no HD file here */

static void save(void)
{
    FILE *f = fopen(file, "w");
    int i;

    if (!f) {
        fprintf(stderr, "[ps4] settings: cannot write %s\n", file);
        return;
    }
    for (i = 0; i < NSET; i++)
        fprintf(f, "%s=%s\n", set[i].key, set[i].word[set[i].v]);
    fflush(f);
    fsync(fileno(f));
    fclose(f);
}

/* 1: there is a file */
static int load(void)
{
    char line[200];
    FILE *f = fopen(file, "r");
    int i, k;

    for (i = 0; i < NSET; i++) {
        set[i].v = set[i].std;
        set[i].fixed = getenv(set[i].env) != NULL;
    }
    if (!f)
        return 0;
    while (fgets(line, sizeof(line), f)) {
        char *eq = strchr(line, '=');

        line[strcspn(line, "\r\n")] = 0;
        if (!eq)
            continue;
        *eq++ = 0;
        for (i = 0; i < NSET; i++)
            for (k = 0; k < set[i].n; k++)
                if (!strcmp(line, set[i].key) && !strcmp(eq, set[i].word[k]))
                    set[i].v = k;
    }
    fclose(f);
    return 1;
}

static void apply(void)
{
    int i;

    fprintf(stderr, "[ps4] PS4 Pro mode: %s\n", sceKernelIsNeoMode() ? "yes" : "no");
    for (i = 0; i < NSET; i++) {
        fprintf(stderr, "[ps4] setting %s: %s%s\n", set[i].key, set[i].word[set[i].v], set[i].fixed ? " (but ep1.ini says otherwise)" : "");
        if (set[i].fixed)
            continue;
        if (i == SHARP)
            setenv(set[i].env, set[i].word[set[i].v], 1);
        else if (i != HD)
            setenv(set[i].env, set[i].v ? "1" : "0", 1);
        else if (!set[i].v)
            setenv(set[i].env, "1", 1);
    }
}

/* ---- the screens ---- */

static const char *base(const char *p) { const char *s = strrchr(p, '/'); return s && s[1] ? s + 1 : p; }

enum { R_START = NSET, R_DISC, R_RESET, NROW };

/* Returns when the player starts the game. */
static void settings(const char *dir, char *disc, size_t n)
{
    static const char *const help_keys[] = { "Up/Down", "choose", "Left/Right", "change", "Cross", "select", "Options", "start the game", NULL };
    static const int order[NROW] = { R_START, SHAPE, SHARP, HD, SPEED, R_DISC, R_RESET };
    int at = 0, i;

    for (;;) {
        int r = order[at], step = 0, pro = r == SHARP && !set[r].fixed && set[r].v > 2;        /* (over 3x) */
        uint32_t b;

        clear("Settings");
        for (i = 0; i < NROW; i++) {
            int k = order[i], y = 150 + i * 52 + (i > 0) * 10 + (i > NSET) * 10, on = i == at, x;
            const struct Setting *s = k < NSET ? &set[k] : NULL;
            const char *name = k == R_START ? "Start the game" : k == R_DISC ? "Disc copy" : k == R_RESET ? "Reset to standard" : s->label;
            const char *value = k == R_DISC ? base(disc) : !s ? "" : s->fixed ? "set in ep1.ini" : k == HD && no_hd ? "no file" : s->name[s->v];
            int can = s && !s->fixed && !(k == HD && no_hd);

            if (on)
                box(LEFT - 20, y - 8, RIGHT - LEFT + 40, 44, BAR);
            text(&ui_text, LEFT, y, name, on ? WHITE : SOFT);
            x = 620;
            if (can && on && s->v > 0)
                text(&ui_text, x - 30, y, "<", ACCENT);
            x = text(&ui_text, x, y, value, can || k == R_DISC ? (on ? WHITE : SOFT) : DIM);
            if (can && on && s->v < s->n - 1)
                text(&ui_text, x + 16, y, ">", ACCENT);
        }
        for (i = 0; i < 2; i++)
            text(&ui_text, LEFT, 560 + i * 32, r == R_DISC ? (i ? "" : "Play from a different copy of your disc.") :
                                               r == R_RESET ? (i ? "" : "All settings above as they were at first. Your saves stay.") :
                                               r == R_START ? (i ? "" : "The settings are kept for next time.") :
                                               r == HD && no_hd ? (i ? "" : "Put hdtex.pak in the folder xenosaga to use them.") :
                                               pro ? (i ? "Not tested on a real Pro yet. If it runs slowly, choose a lower one." :
                                                          "Only for the PS4 Pro: too much work for a normal PS4.") : set[r].help[i], pro ? WARN : SOFT);
        keys(help_keys, 640);
        show();
        b = rt_press();
        if (b & ORBIS_PAD_BUTTON_DOWN)
            at = (at + 1) % NROW;
        else if (b & ORBIS_PAD_BUTTON_UP)
            at = (at + NROW - 1) % NROW;
        else if (b & ORBIS_PAD_BUTTON_LEFT)
            step = -1;
        else if (b & ORBIS_PAD_BUTTON_RIGHT)
            step = 1;
        else if (b & ORBIS_PAD_BUTTON_OPTIONS)
            break;
        else if (b & ORBIS_PAD_BUTTON_CROSS) {
            if (r == R_START)
                break;
            if (r == R_DISC)
                disc_choose(dir, disc, n, 1);
            else if (r == R_RESET) {
                for (i = 0; i < NSET; i++)
                    set[i].v = set[i].std;
                save();
            } else
                step = 2;               /* the next one, around */
        }
        if (step && r < NSET && !set[r].fixed && !(r == HD && no_hd)) {
            int v = set[r].v + (step == 2 ? 1 : step);

            if (step == 2)
                v %= set[r].n;
            if (v >= 0 && v < set[r].n && v != set[r].v) {
                set[r].v = v;
                save();
            }
        }
    }
}

/* dir: the data folder; disc: gets the disc copy to play ("": not set in ep1.ini). Leaves the settings in the environment. */
void setup_run(const char *dir, char *disc, size_t n)
{
    static const char *const start_keys[] = { "Square", "settings", "Triangle", "other disc copy", "Cross", "start now", NULL };
    static const char *const note_keys[] = { "Cross", "play without them", "Square", "settings", NULL };
    static char mark[200];
    char p[220];
    int i, first, have, died = 0, open = 0;

    pic = malloc((size_t)FB_W * FB_H * 4);
    if (!pic)
        rt_fatal("Out of memory", "settings");
    snprintf(file, sizeof(file), "%s/settings.txt", dir);
    snprintf(p, sizeof(p), "%s/hdtex.pak", dir);
    no_hd = !exists(p);
    if (no_hd) {
        snprintf(p, sizeof(p), "%s/mods/Replacements/textures", dir);
        no_hd = !exists(p);
    }
    first = !load();
    /* the app died while it drew its first HD pictures (gl.c, hd_note): play without them */
    snprintf(mark, sizeof(mark), "%s/hd-starting.txt", dir);
    setenv("XENO_PS4_HD_MARK", mark, 1);
    if (exists(mark)) {
        died = set[HD].v && !set[HD].fixed;
        set[HD].v = 0;
        save();
        rt_mark(mark, 0);
        fprintf(stderr, "[ps4] HD pictures: off, they stopped the app last time\n");
    }
    have = disc[0] || disc_saved(dir, disc, n);
    if (!have)
        disc_choose(dir, disc, n, 0);
    if (died) {
        clear("Xenosaga Episode I");
        text(&ui_text, LEFT, 200, "HD pictures are now off.", WARN);
        text(&ui_text, LEFT, 250, "The game stopped last time while they were starting.", WHITE);
        text(&ui_text, LEFT, 284, "You can turn them on again in the settings.", WHITE);
        keys(note_keys, 640);
        show();
        for (;;) {
            uint32_t b = rt_press();

            open = (b & ORBIS_PAD_BUTTON_SQUARE) != 0;
            if (open || (b & ORBIS_PAD_BUTTON_CROSS))
                break;
        }
    } else if (first) {
        open = 1;
    } else {
        for (i = 0; i < 180; i++) {     /* about three seconds */
            uint32_t b = rt_pad_buttons();

            if (b & (ORBIS_PAD_BUTTON_SQUARE | ORBIS_PAD_BUTTON_TRIANGLE | ORBIS_PAD_BUTTON_CROSS)) {
                open = (b & ORBIS_PAD_BUTTON_SQUARE) != 0;
                while (rt_pad_buttons())        /* (let go: one press counts once) */
                    sceKernelUsleep(16000);
                if (b & ORBIS_PAD_BUTTON_TRIANGLE)
                    disc_choose(dir, disc, n, 1);
                break;
            }
            if (i % 6 == 0) {
                clear("Xenosaga Episode I");
                text(&ui_text, LEFT, 200, "Disc copy:", SOFT);
                text(&ui_text, LEFT, 236, base(disc), WHITE);
                box(LEFT, 610, RIGHT - LEFT, 4, BAR);
                box(LEFT, 610, (RIGHT - LEFT) * i / 174, 4, ACCENT);
                keys(start_keys, 640);
                show();
            }
            sceKernelUsleep(16000);
        }
    }
    if (open)
        settings(dir, disc, n);
    if (first)
        save();
    apply();
    clear("Xenosaga Episode I");
    text(&ui_text, LEFT, 200, "Loading...", SOFT);
    show();
    free(pic);
    pic = NULL;
}
