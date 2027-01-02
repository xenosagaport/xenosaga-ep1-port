/*
 * PS4 loader: choosing the player's disc copy.
 *
 * Looks through the folders a PS4 app can open for .iso and .chd files, lists
 * them (an Episode I disc is recognised by its contents, whatever the file is
 * called) and remembers the choice in disc.txt. "Look in folders" browses
 * everything for a copy the search did not find.
 */
#include <dirent.h>
#include <fcntl.h>
#include <orbis/Pad.h>
#include <orbis/libkernel.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include "ps4_boot.h"
#include "runtime.h"

#define PATHLEN 512
#define MAXFOUND 64
#define MAXDIR 2000
#define VISIBLE 20

enum { NOT_EP1, IS_EP1, UNKNOWN, UNREADABLE };
typedef struct { char path[PATHLEN]; long long size; dev_t dev; ino_t ino; int kind, dir; } Entry;

static const char *const roots[] = { "/data", "/mnt/usb0", "/mnt/usb1", "/mnt/usb2", "/mnt/usb3", "/mnt/ext0", "/mnt/ext1",
                                     "/user/data", "/app0/disc" };
#define NROOTS (sizeof(roots) / sizeof(roots[0]))
static int root_ok[NROOTS];
static Entry *list;
static int n_list, seen;

/* ---- recognising a disc ---- */

static uint32_t le32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }

/* the root folder of an Episode I disc has the game's program, SLUS_204.69 */
static int kind_of(const char *p, long long *size)
{
    const char *e = strrchr(p, '.');
    static uint8_t b[2048];
    uint32_t at, len, s, i;
    int fd = open(p, O_RDONLY), r = UNREADABLE;

    *size = 0;
    if (fd < 0)
        return UNREADABLE;
    *size = lseek(fd, 0, SEEK_END);
    if (e && !strcasecmp(e, ".chd"))
        r = lseek(fd, 0, SEEK_SET) == 0 && read(fd, b, 8) == 8 && !memcmp(b, "MComprHD", 8) ? UNKNOWN : UNREADABLE;
    else if (lseek(fd, 16 * 2048, SEEK_SET) >= 0 && read(fd, b, 2048) == 2048 && !memcmp(b + 1, "CD001", 5)) {
        at = le32(b + 158);
        len = le32(b + 166);
        r = NOT_EP1;
        for (s = 0; s < (len + 2047) / 2048 && s < 64 && r == NOT_EP1; s++)
            if (lseek(fd, (off_t)(at + s) * 2048, SEEK_SET) >= 0 && read(fd, b, 2048) == 2048)
                for (i = 0; i + 33 < 2048 && b[i]; i += b[i])
                    if (i + 33 + 11 <= 2048 && b[i + 32] >= 11 && !memcmp(b + i + 33, "SLUS_204.69", 11))
                        r = IS_EP1;
    }
    close(fd);
    return r;
}

static int is_image(const char *name)
{
    const char *e = strrchr(name, '.');

    return e && name[0] != '.' && (!strcasecmp(e, ".iso") || !strcasecmp(e, ".chd"));
}

/* ---- the search ---- */

static void add(const char *p, const struct stat *st)
{
    Entry *e;
    int i;

    for (i = 0; i < n_list; i++)        /* (/user/data and /data can be one folder) */
        if (!strcmp(list[i].path, p) || (st->st_ino && list[i].dev == st->st_dev && list[i].ino == st->st_ino))
            return;
    if (n_list >= MAXFOUND)
        return;
    e = &list[n_list++];
    snprintf(e->path, sizeof(e->path), "%s", p);
    e->dev = st->st_dev;
    e->ino = st->st_ino;
    e->dir = 0;
    e->kind = kind_of(p, &e->size);
}

static void search(const char *dir, int depth)
{
    DIR *d = opendir(dir);
    struct dirent *de;
    struct stat st;
    char p[PATHLEN];

    if (!d)
        return;
    while ((de = readdir(d)) && seen < 30000) {
        if (de->d_name[0] == '.')
            continue;
        seen++;
        if ((size_t)snprintf(p, sizeof(p), "%s/%s", strcmp(dir, "/") ? dir : "", de->d_name) >= sizeof(p) || stat(p, &st) != 0)
            continue;
        if (S_ISDIR(st.st_mode)) {
            if (depth > 0)
                search(p, depth - 1);
        } else if (is_image(de->d_name))
            add(p, &st);
    }
    closedir(d);
}

static int by_kind(const void *a, const void *b)
{
    const Entry *x = a, *y = b;
    static const int rank[] = { [IS_EP1] = 0, [UNKNOWN] = 1, [NOT_EP1] = 2, [UNREADABLE] = 3 };

    return x->dir != y->dir ? y->dir - x->dir : !x->dir && rank[x->kind] != rank[y->kind] ? rank[x->kind] - rank[y->kind]
           : strcasecmp(x->path, y->path);
}

static void search_all(void)
{
    unsigned i;

    scr_clear();
    scr_color(C_HEAD);
    scr_line("Xenosaga Episode I");
    scr_color(C_TEXT);
    scr_line("Looking for disc copies...");
    n_list = seen = 0;
    for (i = 0; i < NROOTS; i++) {
        DIR *d = opendir(roots[i]);

        root_ok[i] = d != NULL;
        if (d) {
            closedir(d);
            search(roots[i], 5);
        }
    }
    qsort(list, n_list, sizeof(*list), by_kind);
    for (i = 0; i < (unsigned)n_list; i++)
        fprintf(stderr, "[ps4] found %s (%lld bytes, kind %d)\n", list[i].path, list[i].size, list[i].kind);
}

/* ---- the screens ---- */

/* newly pressed buttons; holding up or down repeats */
uint32_t rt_press(void)
{
    static uint32_t was = ~0u;
    static int held;
    uint32_t now, hit;

    for (;;) {
        sceKernelUsleep(16000);
        now = rt_pad_buttons();
        hit = now & ~was;
        held = now && now == was ? held + 1 : 0;
        if (held > 24 && held % 4 == 0)
            hit = now & (ORBIS_PAD_BUTTON_UP | ORBIS_PAD_BUTTON_DOWN);
        was = now;
        if (hit)
            return hit;
    }
}

static const char *base(const char *p) { const char *s = strrchr(p, '/'); return s && s[1] ? s + 1 : p; }

static void row(int on, const char *text)
{
    scr_color(on ? 0xffffff : 0x909090);
    scr_line("%s %.118s", on ? " >" : "  ", text);
}

static void message(const char *a, const char *b)
{
    scr_clear();
    scr_color(C_BAD);
    scr_line("%s", a);
    scr_color(C_TEXT);
    scr_line("%s", b);
    scr_line(" ");
    scr_line("Press any button to go back.");
    rt_press();
}

static int usable(const Entry *e)
{
    if (e->kind == IS_EP1 || e->kind == UNKNOWN)
        return 1;
    if (e->kind == UNREADABLE)
        message("This file cannot be read as a disc copy.", "It may be damaged, or not finished copying.");
    else
        message("That is not an Episode I disc.", "This app plays Xenosaga Episode I, the US version (SLUS-20469).");
    return 0;
}

/* lists the folder dir ("" = the places to start from) into list[] */
static void read_folder(const char *dir)
{
    DIR *d;
    struct dirent *de;
    struct stat st;
    unsigned i;

    n_list = 0;
    if (!dir[0]) {
        for (i = 0; i <= NROOTS; i++) {
            const char *p = i < NROOTS ? roots[i] : "/";

            d = opendir(p);
            if (!d)
                continue;
            closedir(d);
            snprintf(list[n_list].path, PATHLEN, "%s", p);
            list[n_list++].dir = 1;
        }
        return;
    }
    d = opendir(dir);
    while (d && (de = readdir(d)) && n_list < MAXDIR) {
        Entry *e = &list[n_list];

        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..") ||
            (size_t)snprintf(e->path, PATHLEN, "%s/%s", strcmp(dir, "/") ? dir : "", de->d_name) >= PATHLEN ||
            stat(e->path, &st) != 0)
            continue;
        e->dir = S_ISDIR(st.st_mode) != 0;
        if (!e->dir && !is_image(de->d_name))
            continue;
        e->kind = UNKNOWN;
        if (!e->dir)
            e->kind = kind_of(e->path, &e->size);
        n_list++;
    }
    if (d)
        closedir(d);
    qsort(list, n_list, sizeof(*list), by_kind);
}

static int browse(char *out, size_t n)
{
    char dir[PATHLEN] = "", s[PATHLEN + 40], *e;
    int at = 0, top, i;
    uint32_t b;

    read_folder(dir);
    for (;;) {
        scr_hold(1);
        scr_clear();
        scr_color(C_HEAD);
        scr_line("Look in folders: %s", dir[0] ? dir : "choose where to start");
        scr_line(" ");
        top = at >= VISIBLE ? at - VISIBLE + 1 : 0;
        for (i = top; i < n_list && i < top + VISIBLE; i++) {
            if (list[i].dir)
                snprintf(s, sizeof(s), "[%s]", dir[0] ? base(list[i].path) : list[i].path);
            else
                snprintf(s, sizeof(s), "%s   %.1f GB", base(list[i].path), list[i].size / 1e9);
            row(i == at, s);
        }
        scr_color(C_TEXT);
        if (!n_list)
            scr_line("   no folders or disc copies here (or the PS4 does not let apps look)");
        scr_line(" ");
        scr_line("Up/Down: move    Cross: open    Circle: back");
        scr_hold(0);
        b = rt_press();
        if (b & ORBIS_PAD_BUTTON_DOWN)
            at = at + 1 < n_list ? at + 1 : 0;
        else if (b & ORBIS_PAD_BUTTON_UP)
            at = at > 0 ? at - 1 : n_list > 0 ? n_list - 1 : 0;
        else if (b & ORBIS_PAD_BUTTON_CIRCLE) {
            if (!dir[0])
                return 0;
            for (i = 0; i < (int)NROOTS; i++)
                if (!strcmp(dir, roots[i]))
                    break;
            e = strrchr(dir, '/');
            if (i < (int)NROOTS || !strcmp(dir, "/"))
                dir[0] = 0;
            else
                e[e == dir] = 0;
            read_folder(dir);
            at = 0;
        } else if ((b & ORBIS_PAD_BUTTON_CROSS) && at < n_list) {
            if (list[at].dir) {
                snprintf(dir, sizeof(dir), "%s", list[at].path);
                read_folder(dir);
                at = 0;
            } else {
                if (usable(&list[at])) {
                    snprintf(out, n, "%s", list[at].path);
                    return 1;
                }
            }
        }
    }
}

static int choose(char *out, size_t n, int back)
{
    static const char *const label[] = { [NOT_EP1] = "not Episode I", [IS_EP1] = "Xenosaga Episode I", [UNKNOWN] = "compressed, not checked",
                                         [UNREADABLE] = "cannot be read" };
    char s[PATHLEN + 80];
    int at = 0, top, i;
    unsigned k;
    uint32_t b;

    search_all();
    for (;;) {
        scr_hold(1);
        scr_clear();
        scr_color(C_HEAD);
        scr_line("Xenosaga Episode I: choose your disc copy");
        scr_line(" ");
        top = at >= VISIBLE ? at - VISIBLE + 1 : 0;
        for (i = top; i < n_list && i < top + VISIBLE; i++) {
            snprintf(s, sizeof(s), "%.70s   %.1f GB   %s", base(list[i].path), list[i].size / 1e9, label[list[i].kind]);
            row(i == at, s);
        }
        scr_color(C_TEXT);
        if (!n_list)
            scr_line("   No .iso or .chd file found.");
        else {
            scr_line(" ");
            scr_line("In: %.118s", list[at].path);
        }
        scr_line(" ");
        scr_line("Up/Down: move    Cross: play    Triangle: look in folders    Square: search again%s", back ? "    Circle: back" : "");
        s[0] = 0;
        for (k = 0; k < NROOTS; k++)
            if (root_ok[k])
                snprintf(s + strlen(s), sizeof(s) - strlen(s), " %s", roots[k]);
        scr_color(0x707070);
        scr_line("Searched:%s", s[0] ? s : " nothing, the PS4 did not open any folder");
        scr_hold(0);
        b = rt_press();
        if (b & ORBIS_PAD_BUTTON_DOWN)
            at = at + 1 < n_list ? at + 1 : 0;
        else if (b & ORBIS_PAD_BUTTON_UP)
            at = at > 0 ? at - 1 : n_list > 0 ? n_list - 1 : 0;
        else if (b & ORBIS_PAD_BUTTON_TRIANGLE) {
            if (browse(out, n))
                return 1;
            search_all();
            at = 0;
        } else if (b & ORBIS_PAD_BUTTON_SQUARE) {
            search_all();
            at = 0;
        } else if ((b & ORBIS_PAD_BUTTON_CROSS) && at < n_list && usable(&list[at])) {
            snprintf(out, n, "%s", list[at].path);
            return 1;
        } else if (back && (b & ORBIS_PAD_BUTTON_CIRCLE))
            return 0;
    }
}

/* The copy chosen before, kept in dir/disc.txt. 0: none, or it is gone. */
int disc_saved(const char *dir, char *out, size_t n)
{
    char p[PATHLEN];
    long long size;
    FILE *f;
    int k;

    snprintf(p, sizeof(p), "%s/disc.txt", dir);
    out[0] = 0;
    f = fopen(p, "r");
    if (f) {
        if (!fgets(out, (int)n, f))
            out[0] = 0;
        out[strcspn(out, "\r\n")] = 0;
        fclose(f);
    }
    return out[0] && (k = kind_of(out, &size)) != NOT_EP1 && k != UNREADABLE;
}

/* Lets the player choose, and remembers it. back: Circle leaves it as it is. */
void disc_choose(const char *dir, char *out, size_t n, int back)
{
    char p[PATHLEN];
    FILE *f;
    int r;

    list = malloc(sizeof(*list) * MAXDIR);
    if (!list)
        rt_fatal("Out of memory", "disc list");
    r = choose(out, n, back);
    free(list);
    if (!r)
        return;
    snprintf(p, sizeof(p), "%s/disc.txt", dir);
    f = fopen(p, "w");
    if (f) {
        fprintf(f, "%s\n", out);
        fclose(f);
    }
}
