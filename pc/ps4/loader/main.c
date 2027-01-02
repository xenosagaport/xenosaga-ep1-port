/*
 * PS4 loader (the package's eboot.bin) for the game image, /app0/xeno1.img.
 *
 * The PS4 loads a program wherever it likes -- the usual 0x00400000 lies
 * inside the PS2 memory the game addresses directly -- and cannot relocate the
 * 32-bit addresses of the game's x32 code. So this small position-independent
 * program maps the PS2 memory windows and a fixed area at 0x08000000, reads
 * the image there and starts it. Every function the image needs from outside
 * is passed as a table (imports.S, generated).
 *
 * Files (in /data/xenosaga, or the folder "xenosaga" on a USB drive):
 *   disc.txt             the disc copy the player chose (pick.c); it can be anywhere
 *   ep1.ini              optional NAME=VALUE lines, the port's XENO_* settings
 *   memcard0/, autosaves/ep1/, ep1/, mods/ep1/   saves, options, replacements
 *   xenosaga1.log        what the last run printed
 */
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <orbis/libkernel.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "ps4_boot.h"
#include "../include/ps4_compat.h"
#include "runtime.h"

extern void *const ps4_imports[];
extern const unsigned int ps4_imports_count;
extern const unsigned long long ps4_imports_hash;
extern char __text_start[], __data_relro_start[];
typedef int (*image_entry)(void *const *, unsigned int, unsigned long long, int, char **);

#define IMAGE "/app0/xeno1.img"

static void map_windows(void)
{
    static const struct { uintptr_t at; size_t len; const char *what; } w[] = {
        { 0x00a80000, 0x01580000, "PS2 memory" },
        { 0x10000000, 0x00010000, "PS2 registers" },
        { 0x11000000, 0x00010000, "VU memory" },
        { 0x12000000, 0x00004000, "GS registers" },
        { 0x70000000, 0x00004000, "scratchpad" },
    };
    uintptr_t self = (uintptr_t)__text_start, self_end;
    OrbisKernelVirtualQueryInfo i;
    unsigned k;
    int r;

    for (self_end = self;;) {           /* the end of this program's own memory */
        memset(&i, 0, sizeof(i));
        if (sceKernelVirtualQuery((void *)self_end, 0, &i, sizeof(i)) != 0 || i.unk04 == 0 ||
            (uintptr_t)i.unk02 <= self_end)
            break;
        self_end = (uintptr_t)i.unk02;
    }
    fprintf(stderr, "[ps4] loader at %#lx-%#lx\n", (unsigned long)self, (unsigned long)self_end);
    for (k = 0; k < sizeof(w) / sizeof(w[0]); k++) {
        r = rt_map_fixed(w[k].at, w[k].len, 3, 0);
        if (r != 0 && (self_end <= w[k].at || self >= w[k].at + w[k].len)) {
            fprintf(stderr, "[ps4] %s at %#lx: 0x%x, replacing what is there\n", w[k].what, (unsigned long)w[k].at,
                    (unsigned)r);
            r = rt_map_fixed(w[k].at, w[k].len, 3, 1);
        }
        if (r != 0)
            rt_fatal("This PS4 cannot give the game the memory it needs",
                     "%s at 0x%lx: error 0x%x (this program is at 0x%lx-0x%lx). Please report this line.", w[k].what,
                     (unsigned long)w[k].at, (unsigned)r, (unsigned long)self, (unsigned long)self_end);
    }
    /* 0x00100000-0x00a80000 held the PS2 program itself. Game code that still
     * has an address in there reads zeros on a PC, so the same here, around
     * this program (the PS4 puts it at 0x00400000). Nothing is replaced: the
     * emulator keeps things of its own behind a program. */
    for (k = 0; k < 2; k++) {
        uintptr_t at = k ? (self_end + K_PAGE - 1) & ~(uintptr_t)(K_PAGE - 1) : 0x00100000, to = k ? 0x00a80000 : self;

        if (to > 0x00a80000)
            to = 0x00a80000;
        if (at >= to)
            continue;
        r = rt_map_fixed(at, to - at, 3, 0);
        fprintf(stderr, "[ps4] old program area %#lx-%#lx: 0x%x\n", (unsigned long)at, (unsigned long)to, (unsigned)r);
    }
}

static image_entry load_image(void)
{
    int fd = open(IMAGE, O_RDONLY), i, r, rwx;
    Elf64_Ehdr eh;
    Elf64_Phdr ph[16];
    uintptr_t lo = ~(uintptr_t)0, hi = 0;

    if (fd < 0 || read(fd, &eh, sizeof(eh)) != sizeof(eh) || memcmp(eh.e_ident, ELFMAG, 4) || eh.e_phnum > 16 ||
        pread(fd, ph, eh.e_phnum * sizeof(ph[0]), eh.e_phoff) != (ssize_t)(eh.e_phnum * sizeof(ph[0])))
        rt_fatal("The game file is missing or damaged", "%s (error %d)", IMAGE, errno);
    for (i = 0; i < eh.e_phnum; i++) {
        if (ph[i].p_type != PT_LOAD)
            continue;
        if (ph[i].p_vaddr < lo)
            lo = ph[i].p_vaddr & ~(uintptr_t)(K_PAGE - 1);
        if (ph[i].p_vaddr + ph[i].p_memsz > hi)
            hi = ph[i].p_vaddr + ph[i].p_memsz;
    }
    hi = (hi + K_PAGE - 1) & ~(uintptr_t)(K_PAGE - 1);
    /* The game writes into its constant data, as it could on the PS2, so
     * everything is writable; code also needs the execute right. */
    r = rt_map_fixed(lo, hi - lo, 7, 0);
    rwx = r == 0;
    if (!rwx) {
        fprintf(stderr, "[ps4] read+write+execute memory: 0x%x, trying mprotect\n", (unsigned)r);
        r = rt_map_fixed(lo, hi - lo, 3, 0);
    }
    if (r != 0)
        rt_fatal("This PS4 cannot give the game the memory it needs", "image at 0x%lx-0x%lx: error 0x%x",
                 (unsigned long)lo, (unsigned long)hi, (unsigned)r);
    for (i = 0; i < eh.e_phnum; i++) {
        size_t done = 0;

        if (ph[i].p_type != PT_LOAD)
            continue;
        while (done < ph[i].p_filesz) {
            ssize_t n = pread(fd, (char *)ph[i].p_vaddr + done, ph[i].p_filesz - done, ph[i].p_offset + done);

            if (n <= 0)
                rt_fatal("The game file is damaged", "%s: read error %d at %zu", IMAGE, errno, done);
            done += n;
        }
    }
    close(fd);
    for (i = 0; !rwx && i < eh.e_phnum; i++)
        if (ph[i].p_type == PT_LOAD && (ph[i].p_flags & PF_X)) {
            r = sceKernelMprotect((void *)(ph[i].p_vaddr & ~(uintptr_t)(K_PAGE - 1)),
                                  (ph[i].p_memsz + (ph[i].p_vaddr & (K_PAGE - 1)) + K_PAGE - 1) & ~(size_t)(K_PAGE - 1), 5);
            if (r != 0)
                rt_fatal("This PS4 does not let the game's code run", "mprotect: error 0x%x", (unsigned)r);
        }
    fprintf(stderr, "[ps4] image %#lx-%#lx, %s, entry %#lx\n", (unsigned long)lo, (unsigned long)hi,
            rwx ? "read+write+execute" : "mprotect", (unsigned long)eh.e_entry);
    return (image_entry)eh.e_entry;
}

/* ---- settings and files ---- */

static int exists(const char *p)
{
    struct stat st;

    return stat(p, &st) == 0;
}

static void set_path(const char *name, const char *dir, const char *leaf, int make)
{
    char p[200];

    snprintf(p, sizeof(p), "%s/%s", dir, leaf);
    if (make)
        sceKernelMkdir(p, 0777);
    setenv(name, p, 0);
}

static void read_ini(const char *dir)
{
    char p[200], line[512];
    FILE *f;

    snprintf(p, sizeof(p), "%s/ep1.ini", dir);
    f = fopen(p, "r");
    if (!f)
        return;
    while (fgets(line, sizeof(line), f)) {
        char *eq = strchr(line, '=');

        line[strcspn(line, "\r\n")] = 0;
        if (line[0] == '#' || !eq)
            continue;
        *eq = 0;
        setenv(line, eq + 1, 1);
        fprintf(stderr, "[ps4] ep1.ini: %s=%s\n", line, eq + 1);
    }
    fclose(f);
}

int main(void)
{
    static char name[] = "xenosaga1", *argv[] = { name, NULL };
    const char *dir;
    char p[200];
    image_entry start;
    int r;

    rt_log_init();
    scr_open();
    log_open("loader.log");
    dir = log_dir();
    if (!dir)
        rt_fatal("No folder can be written", "tried /data/xenosaga, a USB drive and /download0");
    snprintf(p, sizeof(p), "%s/xenosaga1.log", dir);
    {                                   /* keep the run before: it may be the one that failed */
        char old[200];

        snprintf(old, sizeof(old), "%s/xenosaga1-before.log", dir);
        rename(p, old);
    }
    if (!exists("/app0/log-to-tty"))    /* (test builds: the log goes to the emulator's console) */
        rt_log_open(p);
    read_ini(dir);
    {                                   /* start screen, settings; XENO_ISO in ep1.ini: that disc */
        static char disc[512];
        const char *iso = getenv("XENO_ISO");

        if (iso && exists(iso))
            snprintf(disc, sizeof(disc), "%s", iso);
        setup_run(dir, disc, sizeof(disc));
        setenv("XENO_ISO", disc, 1);
    }
    set_path("XENO_SAVE_DIR", dir, "memcard0", 1);
    set_path("XENO_AUTOSAVE_DIR", dir, "autosaves", 1);
    set_path("XENO_PC_MODS_DIR", dir, "mods", 1);
    set_path("XENO_MOD_OPTIONS", dir, "mod-options.dat", 0);
    set_path("XENO_PC_CONTROLS", dir, "controls.txt", 0);
    set_path("XENO_GAME_DIR", dir, "ep1-files", 0);
    setenv("XENO_PC_RENDERER", "gl", 0);        /* the graphics chip (gl.c); sw in ep1.ini: the CPU draws */
    snprintf(p, sizeof(p), "%s/hdtex.pak", dir);        /* HD textures and fonts in one file (pc/tools/hd_pak.py) */
    if (exists(p)) {
        setenv("XENO_PC_TEXTURE_PAK", p, 0);
    } else {
        snprintf(p, sizeof(p), "%s/mods/Replacements/textures", dir);   /* or a folder, as on the PC */
        setenv("XENO_PC_TEXTURE_DIR", p, 0);
    }
    fprintf(stderr, "[ps4] data in %s, disc %s\n", dir, getenv("XENO_ISO"));
    ps4_thread_role(THREAD_GAME, 0);
    map_windows();
    start = load_image();
    r = start(ps4_imports, ps4_imports_count, ps4_imports_hash, 1, argv);
    if (r == -1000)
        rt_fatal("The app's two parts do not belong together", "please install the package again");
    rt_fatal("The game ended", "code %d", r);
}
