/*
 * LD_PRELOAD for the PC build: saves every shader the OpenGL renderer
 * compiles and which ones it links together (GRAB=<dir>), for shaders.py.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned type[65536];
static void *(*real)(const char *);
static unsigned (*create)(unsigned);
static void (*source)(unsigned, int, const char *const *, const int *);
static void (*attach)(unsigned, unsigned);

static unsigned my_create(unsigned t)
{
    unsigned s = create(t);

    type[s & 65535] = t;
    return s;
}

static void my_source(unsigned s, int n, const char *const *v, const int *len)
{
    unsigned t = type[s & 65535];
    char p[500];
    FILE *f;
    int i;

    snprintf(p, sizeof(p), "%s/s%u.%s", getenv("GRAB"), s, t == 0x91B9 ? "comp" : t == 0x8B31 ? "vert" : "frag");
    f = fopen(p, "w");
    for (i = 0; f && i < n; i++) {
        if (len && len[i] >= 0)
            fwrite(v[i], 1, len[i], f);
        else
            fputs(v[i], f);
    }
    if (f)
        fclose(f);
    source(s, n, v, len);
}

static void my_attach(unsigned prog, unsigned s)
{
    char p[500];
    FILE *f;

    snprintf(p, sizeof(p), "%s/links", getenv("GRAB"));
    f = fopen(p, "a");
    if (f) {
        fprintf(f, "%u %u\n", prog, s);
        fclose(f);
    }
    attach(prog, s);
}

void *SDL_GL_GetProcAddress(const char *name)
{
    void *r;

    if (!real)
        real = dlsym(RTLD_NEXT, "SDL_GL_GetProcAddress");
    r = real(name);
    if (!strcmp(name, "glCreateShader"))
        return create = r, (void *)my_create;
    if (!strcmp(name, "glShaderSource"))
        return source = r, (void *)my_source;
    if (!strcmp(name, "glAttachShader"))
        return attach = r, (void *)my_attach;
    return r;
}
