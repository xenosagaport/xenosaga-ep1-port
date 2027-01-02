/*
 * PS4 loader: the part of OpenGL that the GPU renderer (pc/src/pc_gs_gl.inc)
 * uses, on the console's own graphics chip (GCN, the GFX7 generation).
 *
 * Not an OpenGL driver: a fixed list of functions with the semantics that one
 * caller needs. The shaders were compiled beforehand (pc/ps4/gpu/shaders.py)
 * and are found by the hash of their source. Each thread's context records
 * PM4 packets into command buffers of its own; the packets follow what Mesa's
 * RADV emits for a GFX7 chip. One queue runs them all in the order submitted.
 *
 * Memory: everything the chip reads or writes lies in one 4 GB window
 * (GCN_ADDR_HI), because the shaders hold only the lower half of the address
 * of their descriptors. Blocks are recycled by size once the chip is done.
 */
#include <GL/glcorearb.h>
#include <SDL2/SDL.h>
#include <orbis/GnmDriver.h>
#include <orbis/VideoOut.h>
#include <orbis/libkernel.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#include "ps4_boot.h"
#include "runtime.h"
#include "../include/ps4_compat.h"

typedef struct { uint32_t code, size, rsrc1, rsrc2; int set0; } GcnStage;
typedef struct {
    uint64_t hash;
    const char *name;
    enum { GCN_COMP, GCN_COLOR, GCN_BLEND, GCN_DEPTH } mode;
    int nin, set_size;                          /* vertex inputs (0 or 7), bytes of descriptors */
    struct { uint8_t binding; char type; uint16_t off, n; } res[8];     /* (n: an array of textures) */
    struct { char name[8]; uint16_t off, n, stride; } uni[4];
    int uni_size;
    GcnStage vs, ps, cs;
    int vs_vb, vs_base, vs_base_count;          /* user SGPRs, -1: none */
    uint32_t spi_vs_out_config, spi_shader_pos_format, pa_cl_vs_out_cntl, vgt_reuse_off;
    uint32_t db_shader_control, spi_ps_input_ena, spi_ps_input_addr, spi_ps_in_control, spi_shader_z_format,
        spi_shader_col_format, cb_shader_mask;
    int ninputs;
    uint32_t inputs[8];
    int cs_grid, cs_threads[3];
    uint32_t cs_limits;
} GcnProg;
#include "../gpu/gcn_shaders.h"
#define NPROGS ((int)(sizeof(gcn_progs) / sizeof(gcn_progs[0])))

#define LOG(...) fprintf(stderr, "[ps4gpu] " __VA_ARGS__)
static int test_n;
static int test;                        /* XENO_PS4_GPU_TEST: see SDL_GL_SwapWindow */
static int trace, trace_n, trace_at;    /* XENO_PS4_GPU_TRACE=<number>,<picture>: so many draws go to the log, from that picture on */
#define TRACE(...) do { if (trace > 0) LOG(__VA_ARGS__); } while (0)
#define ALIGN(x, a) (((x) + (a) - 1) / (a) * (a))

/* ---- memory ---- */

#define WIN ((uint64_t)GCN_ADDR_HI << 32)
#define GPU_PAGE 0x10000ul
enum { M_FAST, M_CPU };                 /* written by the CPU and used by the chip; also read by the CPU */

typedef struct Block {
    struct Block *next;
    uint8_t *p;
    size_t size;
    int kind;
    uint64_t seq;                       /* free once the chip has passed this submission */
} Block;

static Block *cache[2];
static uint64_t win_next = WIN + 0x10000000;
static size_t mem_total;
static pthread_mutex_t gpu_lock = PTHREAD_MUTEX_INITIALIZER;    /* memory, objects, the queue */
static volatile uint64_t *label;        /* the last submission the chip finished */
static uint64_t submitted;

static void *map_direct(size_t size, int kind)
{
    off_t phys = 0;
    void *p = (void *)win_next;

    size = ALIGN(size, 0x200000ul);
    if (sceKernelAllocateDirectMemory(0, sceKernelGetDirectMemorySize(), size, 0x200000, kind == M_CPU ? 0 : 3, &phys) < 0)
        return NULL;
    if (sceKernelMapDirectMemory(&p, size, 0x33, K_MAP_FIXED, phys, 0x200000) < 0 || (uint64_t)p >> 32 != GCN_ADDR_HI) {
        sceKernelReleaseDirectMemory(phys, size);
        return NULL;
    }
    win_next += size;
    mem_total += size;
    return p;
}

/* gpu_lock held. Sizes are rounded so that blocks can be used again. NULL: no memory left. */
static Block *block_try(size_t size, int kind)
{
    static struct { uint8_t *p; size_t left; } slab[2];
    Block **b, *r;

    if (size < GPU_PAGE)
        size = GPU_PAGE;
    size = size <= 0x1000000 ? (size_t)1 << (64 - __builtin_clzl(size - 1)) : ALIGN(size, 0x400000ul);
    for (b = &cache[kind]; *b; b = &(*b)->next)
        if ((*b)->size == size && (*b)->seq <= *label) {
            r = *b;
            *b = r->next;
            r->next = NULL;
            return r;
        }
    r = calloc(1, sizeof(*r));
    if (size >= 0x400000) {
        r->p = map_direct(size, kind);
    } else {
        if (slab[kind].left < size) {
            slab[kind].p = map_direct(0x1000000, kind);
            slab[kind].left = slab[kind].p ? 0x1000000 : 0;
        }
        slab[kind].left = slab[kind].left / size * size;        /* keeps every block aligned to its size */
        r->p = slab[kind].left ? slab[kind].p + 0x1000000 - slab[kind].left : NULL;
        slab[kind].left -= slab[kind].left ? size : 0;
    }
    if (!r->p) {
        free(r);
        return NULL;
    }
    r->size = size;
    r->kind = kind;
    return r;
}

static Block *block_get(size_t size, int kind)
{
    Block *b = block_try(size, kind);

    if (!b)
        rt_fatal("No graphics memory left", "%zu MB in use, %zu more wanted", mem_total >> 20, size >> 20);
    return b;
}

static void block_put(Block *b);

/* ---- objects ---- */

typedef struct { int used; Block *b; size_t size; GLenum usage; } Buffer;
typedef struct {
    int used, w, h, pw, ph, depth, linear;
    int levels, fmt;                            /* smaller sizes, compressed format (an HD replacement); 0 */
    int seen;                                   /* hd_note */
    GLenum minf, magf, wraps, wrapt;
    Block *b;
} Texture;
typedef struct { int used; GLenum type; uint64_t hash; } Shader;
typedef struct { int used; GLuint sh[2]; const GcnProg *p[2]; uint32_t uni[64]; } Program;    /* p[1]: with a second blend colour */
typedef struct { int used; GLuint color, depth; } Fbo;
typedef struct { GLuint buf; int on, n; size_t stride, off; } Attrib;
struct __GLsync { uint64_t seq; struct __GLsync *next; int dead; };

#define NBUF 64
#define NUNITS 20                               /* texture units: 3, and the draw shader's 16 HD replacements */
#define NTEX 10240                              /* (HD replacements: up to 8192) */
static Buffer bufs[NBUF];
static Texture texs[NTEX];
static Shader shaders[256];
static Program progs[64];
static Fbo fbos[16];
static Attrib vaos[8][8];
static GLuint vao_elem[8];                      /* their index buffers */
static int nvao;
static Block *code, *blank;
static const GcnProg *prog_copy, *prog_fill;

/* the TV picture */
#define OUT_W 1920
#define OUT_H 1080
#define NOUT 4                          /* on the TV, going there, waiting, being drawn */
static uint64_t chip_busy;                /* clock ticks it worked */
static uint32_t *out_px[NOUT];
static int out_cur;

/* ---- contexts ---- */

#define NCB 6
#define CB_WORDS (256 * 1024)
#define CB_DATA (4u << 20)

typedef struct {
    Block *cmd, *data;
    uint64_t seq;
    size_t used;
    volatile uint64_t *clock;           /* the chip's clock at its start and end */
} CmdBuf;

typedef struct Ctx {
    CmdBuf cb[NCB];
    int cur, open;
    uint32_t *c, *c0;                   /* the write position, the start */
    int work, barrier;                  /* W_: sent since the last barrier; B_: the one that is due */
    int left;                           /* drawn data may still be in the chip's caches */
    uint32_t ctxreg[0x400], ctxset[0x20], shreg[0x300], shset[0x18];
    uint32_t prim, ctxnew;
    uint64_t last_set_va;
    GLsync syncs;                       /* made since the last submit */
    Block *freed;                       /* let go since then: the commands recorded may still use them */
    /* OpenGL state */
    GLuint ssbo[16];
    size_t ssbo_off[16], ssbo_size[16];
    GLuint copy_read, copy_write, array_buf, storage_buf;
    GLuint tex[NUNITS];
    int unit;
    GLuint fbo, prog, vao;
    int vp[4], sc[4];
    int scissor, blend, depth_test, dmask;
    GLboolean cm[4];
    GLenum dfunc, beq, beqa, bsf, bdf, bsfa, bdfa;
    float clear[4], point, line;
} Ctx;

static Ctx *ctxs[4];
static int nctx;
static __thread Ctx *cx;
static int gpu_ok;

/* gpu_lock held */
static void block_put(Block *b)
{
    Block **to;

    if (!b)
        return;
    to = cx->open ? &cx->freed : &cache[b->kind];
    b->seq = submitted;
    b->next = *to;
    *to = b;
}

/* ---- packets ---- */

#define PKT3(op, n) (3u << 30 | (uint32_t)((n) - 1) << 16 | (op) << 8)
enum { IT_DISPATCH_DIRECT = 0x15, IT_DRAW_INDEX_2 = 0x27, IT_INDEX_TYPE = 0x2A, IT_NUM_INSTANCES = 0x2F, IT_DRAW_INDEX_AUTO = 0x2D, IT_EVENT_WRITE = 0x46, IT_EVENT_WRITE_EOP = 0x47,
       IT_DMA_DATA = 0x50, IT_ACQUIRE_MEM = 0x58, IT_SET_CONTEXT = 0x69, IT_SET_SH = 0x76, IT_SET_UCONFIG = 0x79 };

static void emit(uint32_t v) { *cx->c++ = v; }

static struct { uint32_t draws, rolls, barriers, stops, runs, submits; uint64_t wait; } stats;    /* (since the last line in the log) */

/* Context registers are only noted here; ctx_flush sends them before a draw. */
static void set_ctx(uint32_t addr, uint32_t v)
{
    uint32_t r = (addr - 0x28000) / 4;

    if ((cx->ctxset[r / 32] >> r % 32 & 1) && cx->ctxreg[r] == v)
        return;
    cx->ctxset[r / 32] |= 1u << r % 32;
    cx->ctxreg[r] = v;
    cx->ctxnew = 1;
}

/* If one of them changed, all of them are sent. The chip keeps several sets
 * of these registers and a change after a draw starts the next set, where
 * some of those that were not written keep what an older set had (seen on
 * the console: the viewport of another picture, and with it a TV picture
 * in the wrong place; emulators have one set). */
static void ctx_flush(void)
{
    uint32_t w, r = 0;

    if (!cx->ctxnew)
        return;
    cx->ctxnew = 0;
    stats.rolls++;
    while (r < 0x400) {
        uint32_t n, end;

        w = cx->ctxset[r / 32] >> r % 32;
        if (!w) {
            r = (r / 32 + 1) * 32;
            continue;
        }
        r += (uint32_t)__builtin_ctz(w);
        end = r + 1;                    /* (DB_Z_INFO, CB_COLOR0_BASE and _CMASK go alone: by the length of a packet
                                         * that starts there shadPS4 takes it for one of Sony's library, with a size behind it) */
        if (r != 0x10 && r != 0x318 && r != 0x31F)
            while (end < 0x400 && cx->ctxset[end / 32] >> end % 32 & 1)
                end++;
        n = end - r;
        emit(PKT3(IT_SET_CONTEXT, n + 1));
        emit(r);
        memcpy(cx->c, cx->ctxreg + r, n * 4);
        cx->c += n;
        r = end;
    }
}

static void set_ctxf(uint32_t addr, float f)
{
    union { float f; uint32_t u; } v = { f };

    set_ctx(addr, v.u);
}

static void set_sh(uint32_t addr, uint32_t v)
{
    uint32_t r = (addr - 0xB000) / 4;

    if ((cx->shset[r / 32] >> r % 32 & 1) && cx->shreg[r] == v)
        return;
    cx->shset[r / 32] |= 1u << r % 32;
    cx->shreg[r] = v;
    emit(PKT3(IT_SET_SH, 2));
    emit(r);
    emit(v);
}

static void event(uint32_t type, uint32_t index)
{
    emit(PKT3(IT_EVENT_WRITE, 1));
    emit(type | index << 8);
}

/* Waits for everything before, writes the chip's caches back and empties
 * them: what was drawn can be read, what was written can be used. */
static void acquire(uint32_t what)
{
    emit(PKT3(IT_ACQUIRE_MEM, 6));
    emit(what);
    emit(0xFFFFFFFF);
    emit(0xFF);
    emit(0);
    emit(0);
    emit(10);
}

static void full_barrier(void)
{
    event(0x2E, 0);                     /* FLUSH_AND_INV_CB_META */
    event(0x2C, 0);                     /* FLUSH_AND_INV_DB_META */
    event(0x0F, 4);                     /* VS_PARTIAL_FLUSH */
    event(0x10, 4);                     /* PS_PARTIAL_FLUSH */
    event(0x07, 4);                     /* CS_PARTIAL_FLUSH */
    acquire(0x2EC07FC0);                /* CB, DB, TC, TCL1, shader constant and instruction caches */
    stats.barriers++;
}

enum { W_DRAW = 1, W_RUN = 2, W_COPY = 4 };     /* cx->work: what was sent since the last barrier */
enum { B_ALL = 1, B_COLOR = 2 };                /* cx->barrier: what is due */

/* Only what the next step needs: a stop between two triangles of a see-through
 * surface comes a thousand times per picture in some scenes. */
static void before_work(void)
{
    if (cx->barrier && (cx->work || (cx->left && cx->barrier & B_ALL))) {
        if (cx->barrier == B_COLOR && cx->work == W_DRAW) {     /* read the picture being drawn */
            event(0x10, 4);
            acquire(0x02C03FC0);                                /* CB, TC, TCL1 */
            stats.stops++;
            cx->left = 1;                                       /* (depth is still in its cache) */
        } else if (cx->work == W_RUN && !cx->left) {            /* read what programs wrote: it is in TC already */
            event(0x07, 4);
            acquire(0x08400000);                                /* TCL1, shader constants */
            stats.stops++;
        } else {
            full_barrier();
            cx->left = 0;
        }
        cx->work = 0;
    }
    cx->barrier = 0;
}

static int cb_done(const CmdBuf *b) { return b->seq <= *label; }

static void wait_seq(uint64_t seq)
{
    uint64_t t0 = sceKernelGetProcessTime();

    while (*label < seq) {
        sceKernelUsleep(100);
        rt_park();
        if (sceKernelGetProcessTime() - t0 > 8000000) {
            LOG("no answer: done %llu, waiting for %llu, submitted %llu\n", (unsigned long long)*label, (unsigned long long)seq,
                (unsigned long long)submitted);
            rt_fatal("The graphics chip stopped answering", "step %llu of %llu", (unsigned long long)*label, (unsigned long long)seq);
        }
    }
    stats.wait += sceKernelGetProcessTime() - t0;
}

/* The chip writes its clock there once it is done with everything before. */
static void chip_clock(volatile uint64_t *to)
{
    emit(PKT3(IT_EVENT_WRITE_EOP, 5));
    emit(0x14 | 5 << 8);                /* CACHE_FLUSH_AND_INV_TS */
    emit((uint32_t)(uintptr_t)to);
    emit((uint32_t)((uintptr_t)to >> 32) | 3u << 29);
    emit(0);
    emit(0);
}

static void begin(void)
{
    CmdBuf *b;

    if (cx->open)
        return;
    cx->cur = (cx->cur + 1) % NCB;
    b = &cx->cb[cx->cur];
    if (!cb_done(b))
        wait_seq(b->seq);
    if (b->clock && b->clock[1] > b->clock[0])
        __atomic_add_fetch(&chip_busy, b->clock[1] - b->clock[0], __ATOMIC_RELAXED);
    if (!b->cmd) {
        pthread_mutex_lock(&gpu_lock);
        b->clock = (volatile uint64_t *)block_get(16, M_CPU)->p;
        b->cmd = block_get(CB_WORDS * 4, M_FAST);
        b->data = block_get(CB_DATA, M_FAST);
        pthread_mutex_unlock(&gpu_lock);
    }
    b->clock[0] = b->clock[1] = 0;
    b->used = 0;
    cx->c = cx->c0 = (uint32_t *)b->cmd->p;
    cx->open = 1;
    memset(cx->ctxset, 0, sizeof(cx->ctxset));
    memset(cx->shset, 0, sizeof(cx->shset));
    cx->prim = ~0u;
    cx->last_set_va = 0;
    chip_clock(b->clock);
    cx->c += sceGnmDrawInitDefaultHardwareState350(cx->c, 256) & 0x1FF;     /* (its size, 256) */
    full_barrier();                     /* the CPU wrote new data; what other buffers drew is read */
    cx->work = cx->barrier = cx->left = 0;
}

/* Memory for the command buffer being recorded: descriptors, uniforms. */
static uint8_t *stream(size_t size)
{
    CmdBuf *b;
    uint8_t *p;

    begin();
    b = &cx->cb[cx->cur];
    size = ALIGN(size, 64ul);
    if (b->used + size > CB_DATA) {
        pthread_mutex_lock(&gpu_lock);
        block_put(b->data);
        b->data = block_get(CB_DATA, M_FAST);
        pthread_mutex_unlock(&gpu_lock);
        b->used = 0;
    }
    p = b->data->p + b->used;
    b->used += size;
    return p;
}

/* The first HD replacements are noted in the log on the disk before and after the chip draws them: an app that
 * dies of one leaves nothing else. And as long as they are new, a file says so: with it there, the next start
 * leaves HD out (main.c). */
static struct { int n, tries; uint64_t since; const char *mark; } hd_new;

static void hd_note(Texture *t)
{
    t->seen = 1;
    if (hd_new.tries >= 40)
        return;
    if (!hd_new.tries++ && (hd_new.mark = getenv("XENO_PS4_HD_MARK")) != NULL)
        rt_mark(hd_new.mark, 1);
    hd_new.n++;
    LOG("HD picture %d: %dx%d, %d sizes, format %d, at %p\n", hd_new.tries, t->w, t->h, t->levels, t->fmt, (void *)t->b->p);
}

static uint64_t submit(void)
{
    CmdBuf *b = &cx->cb[cx->cur];
    GLsync s, n;
    uint64_t seq;
    void *dcb;
    uint32_t bytes;
    int r, k;

    if (!cx->open)
        return cx->cb[cx->cur].seq;
    chip_clock(b->clock + 1);
    pthread_mutex_lock(&gpu_lock);
    seq = submitted + 1;
    for (k = 0; k < 2; k++) {           /* (twice: the first may be written too early on this generation) */
        emit(PKT3(IT_EVENT_WRITE_EOP, 5));
        emit(0x14 | 5 << 8 | 1 << 16 | 1 << 17);        /* CACHE_FLUSH_AND_INV_TS, TCL1 and TC too */
        emit((uint32_t)(uintptr_t)(label + !k));
        emit((uint32_t)((uintptr_t)(label + !k) >> 32) | 2u << 29);
        emit((uint32_t)seq);
        emit((uint32_t)(seq >> 32));
    }
    dcb = cx->c0;
    bytes = (uint32_t)((cx->c - cx->c0) * 4);
    if (hd_new.n) {
        LOG("HD: step %llu goes to the chip with %d new\n", (unsigned long long)seq, hd_new.n);
        rt_log_sync();
    }
    r = sceGnmSubmitCommandBuffers(1, &dcb, &bytes, NULL, NULL);
    submitted = seq;
    b->seq = seq;
    stats.submits++;
    while (cx->freed) {
        Block *e = cx->freed;

        cx->freed = e->next;
        e->seq = seq;
        e->next = cache[e->kind];
        cache[e->kind] = e;
    }
    for (s = cx->syncs; s; s = n) {
        n = s->next;
        s->seq = seq;
        s->next = NULL;
        if (s->dead)
            free(s);
    }
    cx->syncs = NULL;
    pthread_mutex_unlock(&gpu_lock);
    if (r)
        rt_fatal("The graphics chip refused its work", "error %08x, %u bytes", (unsigned)r, bytes);
    cx->open = 0;
    if (hd_new.n) {
        hd_new.n = 0;
        wait_seq(seq);
        LOG("HD: step %llu drawn\n", (unsigned long long)seq);
        rt_log_sync();
        if (!hd_new.since)
            hd_new.since = sceKernelGetProcessTime();
    }
    return seq;
}

static void room(void)
{
    begin();
    if (cx->c - cx->c0 > CB_WORDS - 4096) {
        submit();
        begin();
    }
}

/* ---- descriptors ---- */

static void desc_buffer(uint32_t *d, uint64_t va, size_t size, uint32_t stride)
{
    d[0] = (uint32_t)va;
    d[1] = (uint32_t)(va >> 32) | stride << 16;
    d[2] = (uint32_t)(stride ? size / stride : size);
    d[3] = 4 | 5 << 3 | 6 << 6 | 7 << 9 | 7 << 12 | 4 << 15;
}

static void desc_texture(uint32_t *d, const Texture *t)
{
    uint64_t va = (uint64_t)t->b->p;
    int bi = t->magf == GL_LINEAR, mi = t->minf != GL_NEAREST && t->minf != GL_NEAREST_MIPMAP_NEAREST;
    int cs = t->wraps == GL_CLAMP_TO_EDGE ? 2 : 0, ct = t->wrapt == GL_CLAMP_TO_EDGE ? 2 : 0;

    memset(d, 0, 96);
    d[0] = (uint32_t)(va >> 8);
    d[1] = (uint32_t)(va >> 40) | (t->depth ? 4u << 20 | 7u << 26 : 10u << 20);
    d[2] = (uint32_t)(t->w - 1) | (uint32_t)(t->h - 1) << 14;
    d[3] = (t->depth ? 4 | 0 << 3 | 0 << 6 | 1 << 9 : 4 | 5 << 3 | 6 << 6 | 7 << 9) | (t->linear ? 8u : t->depth ? 0u : t->fmt ? 13u : 14u) << 20 |
        9u << 28;
    d[4] = (uint32_t)(t->pw - 1) << 13;
    if (t->fmt)
        d[1] = (d[1] & ~(0x3Fu << 20)) | (uint32_t)t->fmt << 20;
    if (t->levels > 1) {
        d[3] |= (uint32_t)(t->levels - 1) << 16 | 1u << 25;             /* LAST_LEVEL, POW2_PAD */
        d[21] = 0xFFFu << 12;                                           /* MAX_LOD */
        d[22] = 2u << 26;                                               /* between two of them: both */
    }
    d[20] = (uint32_t)(cs | ct << 3 | 2 << 6);
    d[22] |= (uint32_t)bi << 20 | (uint32_t)mi << 22;
}

static uint64_t buf_va(GLuint name) { return (uint64_t)bufs[name].b->p; }

/* An address in two user SGPRs (the shaders use the upper half in SGPR 1, emulators this one). */
static void set_ptr(uint32_t reg, uint64_t a)
{
    set_sh(reg, (uint32_t)a);
    set_sh(reg + 4, (uint32_t)(a >> 32));
}

static uint64_t make_set(const GcnProg *p, const uint32_t *uni)
{
    uint32_t d[512];
    uint8_t *m;
    int i, k;

    if (!p->set_size)
        return 0;
    memset(d, 0, (size_t)p->set_size);
    for (i = k = 0; i < 8 && p->res[i].type; k + 1 < p->res[i].n ? k++ : (k = 0, i++)) {
        uint32_t *e = d + p->res[i].off / 4 + k * 24;
        int b = p->res[i].binding + k;

        if (p->res[i].type == 't') {
            const Texture *t = &texs[cx->tex[b - 16]];

            if (t->b) {
                desc_texture(e, t);
                if (t->fmt && !t->seen)
                    hd_note(&texs[cx->tex[b - 16]]);
            }
            else {                              /* none: a blank picture, 64x8, reads as 0, 0, 0, 1 */
                e[0] = (uint32_t)((uint64_t)blank->p >> 8);
                e[1] = (uint32_t)((uint64_t)blank->p >> 40) | 10u << 20;
                e[2] = 63 | 7 << 14;
                e[3] = 1 << 9 | 8u << 20 | 9u << 28;
                e[4] = 63 << 13;
            }
        } else if (p->res[i].type == 'u') {
            uint8_t *u = stream(p->uni_size);

            memcpy(u, uni, p->uni_size);
            desc_buffer(e, (uint64_t)u, p->uni_size, 0);
        } else if (bufs[cx->ssbo[b]].b) {
            size_t size = cx->ssbo_size[b] ? cx->ssbo_size[b] : bufs[cx->ssbo[b]].size;

            desc_buffer(e, buf_va(cx->ssbo[b]) + cx->ssbo_off[b], size, 0);
        }
    }
    m = stream(p->set_size);
    memcpy(m, d, p->set_size);
    for (i = 0; trace > 0 && i < 8 && p->res[i].type; i++) {
        const uint32_t *e = d + p->res[i].off / 4;

        LOG("  %c%d: %08x %08x %08x %08x %08x\n", p->res[i].type, p->res[i].binding, e[0], e[1], e[2], e[3], e[4]);
    }
    return (uint64_t)m;
}

/* ---- drawing ---- */

typedef struct {
    const GcnProg *p;
    const uint32_t *uni;
    uint64_t color;                     /* 0: none */
    int cpitch, cheight, clinear, cswap;        /* in pixels */
    const Texture *z;
    int vp[4], sc[4];
    uint32_t mask, blend, depth;
    uint32_t prim, first, count;
    const Attrib *va;
    uint64_t index;                     /* 32-bit indices, first added to each; 0: none */
} Draw;

static uint32_t blend_factor(GLenum f)
{
    switch (f) {
    case GL_ZERO: return 0;
    case GL_ONE: return 1;
    case GL_SRC_ALPHA: return 4;
    case GL_ONE_MINUS_SRC_ALPHA: return 5;
    case GL_SRC1_COLOR: return 15;
    case GL_ONE_MINUS_SRC1_COLOR: return 16;
    }
    LOG("blend factor %04x is missing\n", f);
    return 1;
}

static uint32_t blend_eq(GLenum e) { return e == GL_FUNC_SUBTRACT ? 1 : e == GL_FUNC_REVERSE_SUBTRACT ? 4 : 0; }

static void stage(uint32_t pgm_lo, const GcnStage *s)
{
    uint64_t va = (uint64_t)code->p + s->code;

    set_sh(pgm_lo, (uint32_t)(va >> 8));
    set_sh(pgm_lo + 4, (uint32_t)(va >> 40));
    set_sh(pgm_lo + 8, s->rsrc1);
    set_sh(pgm_lo + 12, s->rsrc2);
}

static void draw(const Draw *d)
{
    const GcnProg *p = d->p;
    uint64_t set;
    int i;
    float xs = d->vp[2] / 2.0f, ys = d->vp[3] / 2.0f, xo = d->vp[0] + xs, yo = d->vp[1] + ys;

    TRACE("draw %s: %ux%u from %u, colour %llx pitch %d height %d%s, depth %llx, view %d %d %d %d, cut %d %d %d %d, mask %x blend %x depth %x\n",
          p->name, d->prim, d->count, d->first, (unsigned long long)d->color, d->cpitch, d->cheight, d->clinear ? " linear" : "",
          d->z ? (unsigned long long)d->z->b->p : 0, d->vp[0], d->vp[1], d->vp[2], d->vp[3], d->sc[0], d->sc[1], d->sc[2], d->sc[3],
          d->mask, d->blend, d->depth);
    room();
    before_work();
    set_ctx(0x28030, 0);                                        /* PA_SC_SCREEN_SCISSOR */
    set_ctx(0x28034, 16384 | 16384 << 16);
    set_ctx(0x28200, 0);                                        /* PA_SC_WINDOW_OFFSET */
    set_ctx(0x28204, 1u << 31);                                 /* PA_SC_WINDOW_SCISSOR */
    set_ctx(0x28208, 16384 | 16384 << 16);
    set_ctx(0x2820C, 0xFFFF);                                   /* PA_SC_CLIPRECT_RULE */
    set_ctx(0x28240, 1u << 31);                                 /* PA_SC_GENERIC_SCISSOR */
    set_ctx(0x28244, 16384 | 16384 << 16);
    /* colour */
    if (d->color) {
        uint32_t tm = (uint32_t)(d->cpitch / 8 - 1), sm = (uint32_t)((size_t)d->cpitch * d->cheight / 64 - 1);

        set_ctx(0x28C60, (uint32_t)(d->color >> 8));            /* CB_COLOR0_BASE, PITCH, SLICE, VIEW */
        set_ctx(0x28C64, tm | tm << 20);
        set_ctx(0x28C68, sm);
        set_ctx(0x28C6C, 0);
        set_ctx(0x28C70, 0x28028 | (d->cswap ? 1u << 11 : 0));  /* INFO: 8_8_8_8, BLEND_CLAMP, SIMPLE_FLOAT */
        set_ctx(0x28C74, d->clinear ? 8 | 8 << 5 : 14 | 14 << 5);       /* ATTRIB: the tile mode */
        set_ctx(0x28C7C, (uint32_t)(d->color >> 8));            /* CMASK, FMASK (neither is used) */
        set_ctx(0x28C80, 0);
        set_ctx(0x28C84, (uint32_t)(d->color >> 8));
        set_ctx(0x28C88, sm);
    } else {
        set_ctx(0x28C70, 0);
    }
    for (i = 1; i < 8; i++)
        set_ctx(0x28C70 + i * 0x3C, 0);
    set_ctx(0x28238, d->color ? d->mask : 0);                   /* CB_TARGET_MASK */
    set_ctx(0x2823C, p->cb_shader_mask);
    set_ctx(0x28780, d->blend);                                 /* CB_BLEND0_CONTROL */
    set_ctx(0x28808, d->color && d->mask ? 0x00CC0010 : 0x00CC0000);    /* CB_COLOR_CONTROL: normal, or disabled */
    /* depth */
    set_ctx(0x28000, 0x60);                                     /* DB_RENDER_CONTROL: no compression (no HTILE) */
    set_ctx(0x28004, 1);                                        /* DB_COUNT_CONTROL */
    set_ctx(0x28008, 0);                                        /* DB_DEPTH_VIEW */
    set_ctx(0x2800C, 0);                                        /* DB_RENDER_OVERRIDE, OVERRIDE2 */
    set_ctx(0x28010, 0);
    set_ctx(0x28014, 0);                                        /* DB_HTILE_DATA_BASE */
    set_ctx(0x28ABC, 0);                                        /* DB_HTILE_SURFACE */
    if (d->z) {
        uint32_t zb = (uint32_t)((uint64_t)d->z->b->p >> 8);

        /* 2D tiles, pipes P8_32x32_16x16, banks 1x4, aspect 4, 16 banks; 64 bytes per tile split (tile mode 0) */
        set_ctx(0x2803C, 1 | 4 << 4 | 12 << 8 | 0 << 13 | 2 << 15 | 2 << 17 | 3 << 19);
        set_ctx(0x28040, 3 | 1u << 31);                         /* DB_Z_INFO: 32_FLOAT, ZRANGE_PRECISION */
        set_ctx(0x28044, 0);
        set_ctx(0x28048, zb);
        set_ctx(0x2804C, zb);
        set_ctx(0x28050, zb);
        set_ctx(0x28054, zb);
        set_ctx(0x28058, (uint32_t)(d->z->pw / 8 - 1) | (uint32_t)(d->z->ph / 8 - 1) << 11);
        set_ctx(0x2805C, (uint32_t)((size_t)d->z->pw * d->z->ph / 64 - 1));
    } else {
        set_ctx(0x28040, 0);
        set_ctx(0x28044, 0);
    }
    set_ctx(0x28800, d->z ? d->depth : 0);                      /* DB_DEPTH_CONTROL */
    set_ctx(0x2880C, p->db_shader_control);
    set_ctx(0x28B70, 0);                                        /* DB_ALPHA_TO_MASK */
    /* the vertex shader */
    stage(0xB120, &p->vs);
    set_ctx(0x286C4, p->spi_vs_out_config);
    set_ctx(0x2870C, p->spi_shader_pos_format);
    set_ctx(0x2881C, p->pa_cl_vs_out_cntl);
    set_ctx(0x28AB4, p->vgt_reuse_off);
    set_ctx(0x28B54, 0);                                        /* VGT_SHADER_STAGES_EN: vertex only */
    set_ctx(0x28A40, 0);                                        /* VGT_GS_MODE */
    set_ctx(0x28A84, 0);                                        /* VGT_PRIMITIVEID_EN */
    /* the pixel shader */
    stage(0xB020, &p->ps);
    set_ctx(0x286CC, p->spi_ps_input_ena);
    set_ctx(0x286D0, p->spi_ps_input_addr);
    set_ctx(0x286D8, p->spi_ps_in_control);
    set_ctx(0x286E0, 0);                                        /* SPI_BARYC_CNTL */
    for (i = 0; i < p->ninputs; i++)
        set_ctx(0x28644 + i * 4, p->inputs[i]);
    set_ctx(0x28710, p->spi_shader_z_format);
    set_ctx(0x28714, p->spi_shader_col_format);
    /* viewport: window row 0 is the first row in memory, at the top */
    set_ctxf(0x2843C, xs);
    set_ctxf(0x28440, xo);
    set_ctxf(0x28444, -ys);
    set_ctxf(0x28448, yo);
    set_ctxf(0x2844C, 1);
    set_ctxf(0x28450, 0);
    set_ctxf(0x282D0, 0);
    set_ctxf(0x282D4, 1);
    set_ctx(0x28250, (uint32_t)d->sc[0] | (uint32_t)d->sc[1] << 16 | 1u << 31);
    set_ctx(0x28254, (uint32_t)(d->sc[0] + d->sc[2]) | (uint32_t)(d->sc[1] + d->sc[3]) << 16);
    set_ctx(0x28818, 0x43F);                                    /* PA_CL_VTE_CNTL: all scales and offsets, W0 is 1/W */
    set_ctx(0x28234, 0);                                        /* PA_SU_HARDWARE_SCREEN_OFFSET */
    set_ctxf(0x28BE8, (32767 - yo) / ys);                       /* guard band */
    set_ctxf(0x28BEC, 1);
    set_ctxf(0x28BF0, (32767 - xo) / xs);
    set_ctxf(0x28BF4, 1);
    set_ctx(0x28810, 0x01080000);                               /* PA_CL_CLIP_CNTL: depth 0..1 */
    set_ctx(0x28814, 0x80240);                                  /* PA_SU_SC_MODE_CNTL: flat values from the last vertex */
    set_ctx(0x28BE4, 1 | 2 << 1 | 5 << 3);                      /* PA_SU_VTX_CNTL: pixel centres at .5, 1/256 */
    set_ctx(0x28A48, 2);                                        /* PA_SC_MODE_CNTL_0 */
    set_ctx(0x28BE0, 0);                                        /* PA_SC_AA_CONFIG */
    set_ctx(0x28C38, 0xFFFFFFFF);
    set_ctx(0x28C3C, 0xFFFFFFFF);
    set_ctx(0x28BDC, 0);                                        /* PA_SC_LINE_CNTL */
    set_ctx(0x28A00, (uint32_t)(cx->point * 8) | (uint32_t)(cx->point * 8) << 16);
    set_ctx(0x28A04, 0xFFFFu << 16);
    set_ctx(0x28A08, (uint32_t)(cx->line * 8));
    set_ctx(0x28A6C, d->prim == GL_POINTS ? 0 : d->prim == GL_LINES ? 1 : 2);       /* VGT_GS_OUT_PRIM_TYPE */
    set_ctx(0x28A94, 0);                                        /* VGT_MULTI_PRIM_IB_RESET_EN */
    set_ctx(0x28400, ~0u);                                      /* VGT_MAX_VTX_INDX, MIN, INDX_OFFSET */
    set_ctx(0x28404, 0);
    set_ctx(0x28408, 0);
    /* what the shaders read */
    set = make_set(p, d->uni);
    set_sh(0xB134, GCN_ADDR_HI);                                /* user SGPR 1: the upper half of all these addresses */
    set_sh(0xB034, GCN_ADDR_HI);
    if (p->vs.set0 >= 0)
        set_ptr(0xB130 + p->vs.set0 * 4, set);
    if (p->ps.set0 >= 0)
        set_ptr(0xB030 + p->ps.set0 * 4, set);
    if (p->vs_vb >= 0) {
        uint32_t *v = (uint32_t *)stream(16);
        const Buffer *b = &bufs[d->va[0].buf];

        desc_buffer(v, (uint64_t)b->b->p, b->size, (uint32_t)d->va[0].stride);
        v[3] = 4 | 5 << 3 | 6 << 6 | 7 << 9 | 4 << 12 | 4 << 15;
        set_ptr(0xB130 + p->vs_vb * 4, (uint64_t)v);
    }
    if (p->vs_base >= 0) {
        set_sh(0xB130 + p->vs_base * 4, d->first);
        if (p->vs_base_count > 1)
            set_sh(0xB130 + p->vs_base * 4 + 4, 0);
    }
    if (cx->prim != d->prim) {
        cx->prim = d->prim;
        emit(PKT3(IT_SET_UCONFIG, 2));
        emit(0x242);                                            /* VGT_PRIMITIVE_TYPE */
        emit(d->prim == GL_POINTS ? 1 : d->prim == GL_LINES ? 2 : d->prim == GL_TRIANGLES ? 4 : 6);
        emit(PKT3(IT_NUM_INSTANCES, 1));
        emit(1);
    }
    ctx_flush();
    stats.draws++;
    trace -= trace > 0;
    if (d->index) {
        emit(PKT3(IT_INDEX_TYPE, 1));
        emit(1);                                                /* 32 bits */
        emit(PKT3(IT_DRAW_INDEX_2, 5));
        emit(d->count);
        emit((uint32_t)d->index);
        emit((uint32_t)(d->index >> 32));
        emit(d->count);
        emit(0);
    } else {
        emit(PKT3(IT_DRAW_INDEX_AUTO, 2));
        emit(d->count);
        emit(2);
    }
    cx->work |= W_DRAW;
}

static void target_color(Draw *d, const Texture *t)
{
    d->color = (uint64_t)t->b->p;
    d->cpitch = t->pw;
    d->cheight = t->ph;
    d->clinear = t->linear;
    d->cswap = 0;
}

/* The fixed parts of a helper draw over a rectangle of a picture. */
static void helper(Draw *d, const GcnProg *p, const void *uni, int w, int h, int x, int y, int rw, int rh)
{
    memset(d, 0, sizeof(*d));
    d->p = p;
    d->uni = uni;
    d->vp[2] = w;
    d->vp[3] = h;
    d->sc[0] = x;
    d->sc[1] = y;
    d->sc[2] = rw;
    d->sc[3] = rh;
    d->mask = 15;
    d->prim = GL_TRIANGLES;
    d->count = 3;
}

static void out_target(Draw *d)
{
    d->color = (uint64_t)out_px[out_cur];
    d->cpitch = OUT_W;
    d->cheight = ALIGN(OUT_H, 8);
    d->clinear = d->cswap = 1;
}

/* ---- OpenGL ---- */

static GLuint name_new(int *used, size_t each, int n)
{
    int i;

    pthread_mutex_lock(&gpu_lock);
    for (i = 1; i < n; i++) {
        int *u = (int *)((char *)used + each * i);

        if (!*u) {
            *u = 1;
            pthread_mutex_unlock(&gpu_lock);
            return (GLuint)i;
        }
    }
    rt_fatal("The graphics code ran out of names", "%d", n);
}

static const GLubyte *APIENTRY x_glGetString(GLenum n)
{
    return (const GLubyte *)(n == GL_VENDOR ? "PS4" : n == GL_RENDERER ? "PlayStation 4 graphics chip" : "4.3 (the renderer's subset)");
}

static GLenum APIENTRY x_glGetError(void) { return GL_NO_ERROR; }
static void APIENTRY x_glGetIntegerv(GLenum n, GLint *v) { *v = n == GL_SHADER_STORAGE_BUFFER_OFFSET_ALIGNMENT ? 256 : 0; }

static void enable(GLenum n, int on)
{
    if (n == GL_SCISSOR_TEST)
        cx->scissor = on;
    else if (n == GL_BLEND)
        cx->blend = on;
    else if (n == GL_DEPTH_TEST)
        cx->depth_test = on;
}

static void APIENTRY x_glEnable(GLenum n) { enable(n, 1); }
static void APIENTRY x_glDisable(GLenum n) { enable(n, 0); }

static void APIENTRY x_glFlush(void) { submit(); }
static void APIENTRY x_glFinish(void) { wait_seq(submit()); }

/* buffers */

static void APIENTRY x_glGenBuffers(GLsizei n, GLuint *v)
{
    while (n--)
        *v++ = name_new(&bufs[0].used, sizeof(bufs[0]), NBUF);
}

static GLuint *bind_point(GLenum t)
{
    return t == GL_ARRAY_BUFFER ? &cx->array_buf : t == GL_ELEMENT_ARRAY_BUFFER ? &vao_elem[cx->vao] : t == GL_COPY_READ_BUFFER ? &cx->copy_read :
        t == GL_COPY_WRITE_BUFFER ? &cx->copy_write : &cx->storage_buf;
}

static void APIENTRY x_glBindBuffer(GLenum t, GLuint b) { *bind_point(t) = b; }

static void buf_new(Buffer *b, size_t size, int kind)
{
    pthread_mutex_lock(&gpu_lock);
    block_put(b->b);
    b->b = block_get(size, kind);
    pthread_mutex_unlock(&gpu_lock);
}

static void APIENTRY x_glBufferData(GLenum t, GLsizeiptr size, const void *data, GLenum usage)
{
    Buffer *b = &bufs[*bind_point(t)];

    buf_new(b, size, usage == GL_STREAM_READ ? M_CPU : M_FAST);
    b->size = size;
    b->usage = usage;
    if (data)
        memcpy(b->b->p, data, size);
}

/* Two uses (pc_gs_gl.inc): a GL_STREAM_DRAW buffer is filled from the front
 * and replaced when full, so nothing written here is in use; in the others the
 * write at 0 replaces all that matters, so each gets memory of its own. */
static void APIENTRY x_glBufferSubData(GLenum t, GLintptr off, GLsizeiptr size, const void *data)
{
    Buffer *b = &bufs[*bind_point(t)];

    if (size <= 0)
        return;
    if (b->usage != GL_STREAM_DRAW) {
        if (off)
            rt_fatal("The graphics code did something new", "glBufferSubData at %ld", (long)off);
        buf_new(b, size, M_FAST);
        b->size = size;
    }
    memcpy(b->b->p + off, data, size);
}

/* (pc_gs_gl.inc) New memory for the buffer bound to t, and where it is: the
 * renderer writes its vertices and textures there itself. What was drawn from
 * the old memory still has it. */
static void *APIENTRY x_pcStream(GLenum t, GLsizeiptr size)
{
    Buffer *b = &bufs[*bind_point(t)];

    buf_new(b, size, M_FAST);
    b->size = size;
    b->usage = GL_STREAM_DRAW;
    return b->b->p;
}

static void dma(uint64_t to, uint64_t from, size_t size)
{
    while (size) {
        uint32_t n = size > 0x100000 ? 0x100000 : (uint32_t)size;

        emit(PKT3(IT_DMA_DATA, 6));
        emit(3u << 29 | 1u << 31 | 0u << 20);           /* from the L2 cache to memory, wait for the one before */
        emit((uint32_t)from);
        emit((uint32_t)(from >> 32));
        emit((uint32_t)to);
        emit((uint32_t)(to >> 32));
        emit(n);
        from += n;
        to += n;
        size -= n;
    }
}

static void buf_copy(uint64_t to, uint64_t from, size_t size)
{
    room();
    cx->barrier = B_ALL;
    cx->work = W_DRAW | W_RUN | W_COPY;
    before_work();
    dma(to, from, size);
    cx->work |= W_COPY;
    cx->barrier = B_ALL;
}

static void APIENTRY x_glCopyBufferSubData(GLenum rt, GLenum wt, GLintptr ro, GLintptr wo, GLsizeiptr size)
{
    buf_copy(buf_va(*bind_point(wt)) + wo, buf_va(*bind_point(rt)) + ro, size);
}

static void APIENTRY x_glGetBufferSubData(GLenum t, GLintptr off, GLsizeiptr size, void *out)
{
    Buffer *b = &bufs[*bind_point(t)];

    if (b->usage == GL_STREAM_READ) {           /* (its caller waited for the fence) */
        memcpy(out, b->b->p + off, size);
    } else {
        Block *s;

        pthread_mutex_lock(&gpu_lock);
        s = block_get(size, M_CPU);
        pthread_mutex_unlock(&gpu_lock);
        buf_copy((uint64_t)s->p, (uint64_t)b->b->p + off, size);
        x_glFinish();
        memcpy(out, s->p, size);
        pthread_mutex_lock(&gpu_lock);
        block_put(s);                   /* (nothing is being recorded after the glFinish) */
        pthread_mutex_unlock(&gpu_lock);
    }
}

static void APIENTRY x_glBindBufferBase(GLenum t, GLuint i, GLuint b)
{
    cx->ssbo[i] = cx->storage_buf = b;
    cx->ssbo_off[i] = cx->ssbo_size[i] = 0;
}

static void APIENTRY x_glBindBufferRange(GLenum t, GLuint i, GLuint b, GLintptr off, GLsizeiptr size)
{
    cx->ssbo[i] = cx->storage_buf = b;
    cx->ssbo_off[i] = off;
    cx->ssbo_size[i] = size;
}

/* programs */

static GLuint APIENTRY x_glCreateShader(GLenum type)
{
    GLuint s = name_new(&shaders[0].used, sizeof(shaders[0]), 256);

    shaders[s].type = type;
    return s;
}

static void APIENTRY x_glShaderSource(GLuint s, GLsizei n, const GLchar *const *v, const GLint *len)
{
    uint64_t h = 0xcbf29ce484222325u;
    const char *c;

    for (; n--; v++)
        for (c = *v; *c; c++)
            h = (h ^ (uint8_t)*c) * 0x100000001b3u;
    shaders[s].hash = h;
}

static void APIENTRY x_glCompileShader(GLuint s) { }
static void APIENTRY x_glDeleteShader(GLuint s) { shaders[s].used = 0; }
static void APIENTRY x_glGetShaderiv(GLuint s, GLenum n, GLint *v) { *v = 1; }
static void APIENTRY x_glGetShaderInfoLog(GLuint s, GLsizei n, GLsizei *len, GLchar *out) { *out = 0; }

static GLuint APIENTRY x_glCreateProgram(void)
{
    GLuint p = name_new(&progs[0].used, sizeof(progs[0]), 64);

    memset(progs[p].sh, 0, sizeof(progs[p].sh));
    return p;
}

static void APIENTRY x_glAttachShader(GLuint p, GLuint s) { progs[p].sh[shaders[s].type == GL_FRAGMENT_SHADER] = s; }

static void APIENTRY x_glLinkProgram(GLuint n)
{
    Program *p = &progs[n];
    uint64_t h = shaders[p->sh[0]].hash;
    int i;

    if (p->sh[1])
        h = h * 31 + shaders[p->sh[1]].hash;
    p->p[0] = p->p[1] = NULL;
    memset(p->uni, 0, sizeof(p->uni));
    for (i = 0; i < NPROGS; i++)
        if (gcn_progs[i].hash == h)
            p->p[gcn_progs[i].mode == GCN_BLEND] = &gcn_progs[i];
    if (!p->p[0])
        LOG("no GCN code for the program %016llx (run pc/ps4/gpu/shaders.py again)\n", (unsigned long long)h);
}

static void APIENTRY x_glGetProgramiv(GLuint p, GLenum n, GLint *v) { *v = progs[p].p[0] != NULL; }
static void APIENTRY x_glGetProgramInfoLog(GLuint p, GLsizei n, GLsizei *len, GLchar *out) { strcpy(out, "no code for this console"); }
static void APIENTRY x_glUseProgram(GLuint p) { cx->prog = p; }

static GLint APIENTRY x_glGetUniformLocation(GLuint p, const GLchar *name)
{
    int i;

    for (i = 0; progs[p].p[0] && i < 4 && progs[p].p[0]->uni[i].name[0]; i++)
        if (!strcmp(progs[p].p[0]->uni[i].name, name))
            return i;
    return -1;
}

static void uniform(GLuint prog, GLint loc, int n, const void *v)
{
    Program *p = &progs[prog];
    int i;

    for (i = 0; loc >= 0 && p->p[0] && i < n && i < p->p[0]->uni[loc].n; i++)
        p->uni[(p->p[0]->uni[loc].off + i * p->p[0]->uni[loc].stride) / 4] = ((const uint32_t *)v)[i];
}

static void APIENTRY x_glUniform1uiv(GLint l, GLsizei n, const GLuint *v) { uniform(cx->prog, l, n, v); }
static void APIENTRY x_glUniform1iv(GLint l, GLsizei n, const GLint *v) { uniform(cx->prog, l, n, v); }
static void APIENTRY x_glUniform1i(GLint l, GLint v) { uniform(cx->prog, l, 1, &v); }
static void APIENTRY x_glUniform4fv(GLint l, GLsizei n, const GLfloat *v) { uniform(cx->prog, l, 4, v); }

static void APIENTRY x_glProgramUniform2ui(GLuint p, GLint l, GLuint a, GLuint b)
{
    GLuint v[2] = { a, b };

    uniform(p, l, 2, v);
}

static void look(void)
{
    if ((test & 16) && ++test_n % 200 == 0) {       /* what is in the buffers, as the CPU sees them */
        int k;

        for (k = 0; k < 8; k++) {
            const Buffer *b = &bufs[cx->ssbo[k]];
            const uint32_t *v;
            size_t n = 0, j, first = 0;

            if (!b->b)
                continue;
            v = (const uint32_t *)((uint8_t *)b->b->p + cx->ssbo_off[k]);
            for (j = 0; j < (cx->ssbo_size[k] ? cx->ssbo_size[k] : b->size) / 4; j++)
                if (v[j] && !n++)
                    first = j;
            LOG("look: buffer %d at %p: %zu of %zu words are not 0, from %zu on: %08x %08x %08x %08x %08x\n", k, (void *)v, n, j, first,
                v[first], v[first + 1], v[first + 2], v[first + 3], v[first + 4]);
        }
    }
}

static void APIENTRY x_glDispatchCompute(GLuint x, GLuint y, GLuint z)
{
    const GcnProg *p = progs[cx->prog].p[0];
    uint64_t set;
    int i;

    TRACE("compute %s: %u %u %u\n", p->name, x, y, z);
    look();
    room();
    before_work();
    set_sh(0xB830, (uint32_t)(((uint64_t)code->p + p->cs.code) >> 8));          /* COMPUTE_PGM_LO, HI */
    set_sh(0xB834, (uint32_t)(((uint64_t)code->p + p->cs.code) >> 40));
    set_sh(0xB848, p->cs.rsrc1);
    set_sh(0xB84C, p->cs.rsrc2);
    for (i = 0; i < 3; i++)
        set_sh(0xB81C + i * 4, (uint32_t)p->cs_threads[i]);
    set_sh(0xB860, 0);                                  /* COMPUTE_TMPRING_SIZE */
    set = make_set(p, progs[cx->prog].uni);
    set_sh(0xB904, GCN_ADDR_HI);
    if (p->cs.set0 >= 0)
        set_ptr(0xB900 + p->cs.set0 * 4, set);
    if (p->cs_grid >= 0) {
        uint32_t *g = (uint32_t *)stream(16);           /* (the program gets their address, not the numbers) */

        g[0] = x;
        g[1] = y;
        g[2] = z;
        set_ptr(0xB900 + p->cs_grid * 4, (uint64_t)g);
    }
    trace -= trace > 0;
    emit(PKT3(IT_DISPATCH_DIRECT, 4) | 2);              /* (2: a compute packet) */
    emit(x);
    emit(y);
    emit(z);
    emit(0x45);                                         /* enable, start at 0, ordered */
    cx->work |= W_RUN;
    stats.runs++;
}

static void APIENTRY x_glMemoryBarrier(GLbitfield b) { cx->barrier |= B_ALL; }
static void APIENTRY x_glTextureBarrier(void) { cx->barrier |= B_COLOR; }

/* textures */

static void APIENTRY x_glGenTextures(GLsizei n, GLuint *v)
{
    while (n--) {
        *v = name_new(&texs[0].used, sizeof(texs[0]), NTEX);
        memset(&texs[*v], 0, sizeof(texs[0]));
        texs[*v].used = 1;
        texs[*v].minf = texs[*v].magf = GL_LINEAR;
        v++;
    }
}

static void APIENTRY x_glDeleteTextures(GLsizei n, const GLuint *v)
{
    int i;

    for (; n--; v++) {
        if (!*v)
            continue;
        pthread_mutex_lock(&gpu_lock);
        block_put(texs[*v].b);
        texs[*v].b = NULL;
        texs[*v].used = 0;
        pthread_mutex_unlock(&gpu_lock);
        for (i = 0; i < NUNITS; i++)
            if (cx->tex[i] == *v)
                cx->tex[i] = 0;
    }
}

static void APIENTRY x_glActiveTexture(GLenum u) { cx->unit = (int)(u - GL_TEXTURE0); }
static void APIENTRY x_glBindTexture(GLenum t, GLuint n) { cx->tex[cx->unit] = n; }

static void APIENTRY x_glTexStorage2D(GLenum t, GLsizei levels, GLenum fmt, GLsizei w, GLsizei h)
{
    Texture *x = &texs[cx->tex[cx->unit]];

    x->w = w;
    x->h = h;
    x->depth = fmt == GL_DEPTH_COMPONENT32F;
    x->pw = ALIGN(w, 256);              /* whole large tiles: 128x64 pixels for colour, 256x128 for depth */
    x->ph = ALIGN(h, 128);
    pthread_mutex_lock(&gpu_lock);
    block_put(x->b);
    x->b = block_get((size_t)x->pw * x->ph * 4, M_FAST);
    pthread_mutex_unlock(&gpu_lock);
}

static void APIENTRY x_glTexParameteri(GLenum t, GLenum n, GLint v)
{
    Texture *x = &texs[cx->tex[cx->unit]];

    if (n == GL_TEXTURE_MAX_LEVEL) {
        x->levels = v + 1;
        return;
    }
    *(n == GL_TEXTURE_MIN_FILTER ? &x->minf : n == GL_TEXTURE_MAG_FILTER ? &x->magf :
      n == GL_TEXTURE_WRAP_S ? &x->wraps : &x->wrapt) = (GLenum)v;
}

/* A whole new picture (movies, stills): rows in memory one after the other. */
static void APIENTRY x_glTexSubImage2D(GLenum t, GLint level, GLint x0, GLint y0, GLsizei w, GLsizei h, GLenum f, GLenum ty,
                                       const void *px)
{
    Texture *x = &texs[cx->tex[cx->unit]];
    int y;

    if (x0 || y0 || w != x->w || h != x->h)
        rt_fatal("The graphics code did something new", "glTexSubImage2D of a part");
    x->linear = 1;
    x->pw = ALIGN(w, 64);
    x->ph = ALIGN(h, 8);
    pthread_mutex_lock(&gpu_lock);
    block_put(x->b);
    x->b = block_get((size_t)x->pw * x->ph * 4, M_FAST);
    pthread_mutex_unlock(&gpu_lock);
    for (y = 0; y < h; y++)
        memcpy(x->b->p + (size_t)y * x->pw * 4, (const char *)px + (size_t)y * w * 4, (size_t)w * 4);
}

/* HD replacements (pc_gs_hdtex.inc): kept compressed. Their blocks are in tiles of 8x8 (Thin_1dThin): AMD's drivers never give
 * this chip a compressed picture as plain rows (ac_surface.c: "It doesn't work with BC formats"), and the app died on a PS4
 * when such pictures were first drawn. */

static int bc_format(GLenum f)          /* the chip's number for it */
{
    switch (f) {
    case GL_COMPRESSED_RGBA_S3TC_DXT1_EXT: return 35;
    case GL_COMPRESSED_RGBA_S3TC_DXT3_EXT: return 36;
    case GL_COMPRESSED_RGBA_S3TC_DXT5_EXT: return 37;
    case 0x8DBB: return 38;             /* GL_COMPRESSED_RED_RGTC1 */
    case 0x8DBD: return 39;             /* GL_COMPRESSED_RG_RGTC2 */
    case 0x8E8C: return 41;             /* GL_COMPRESSED_RGBA_BPTC_UNORM */
    }
    return 10;                          /* 8_8_8_8 */
}

/* Where the chip looks for level l: its offset; the width of its rows and their number, in blocks (pixels).
 * With smaller sizes behind it, everything is rounded up to a power of two (the same as Mesa's for this chip: 54959 of
 * 54959 levels of 20000 compressed pictures of any size). */
static size_t level_at(const Texture *x, int l, int block, int *pitch, int *rows)
{
    size_t at = 0;
    int k, px = x->fmt == 10 ? 1 : 4;

    for (k = 0;; k++) {
        int w = x->w >> k ? x->w >> k : 1, h = x->h >> k ? x->h >> k : 1;

        if (k && x->w > 1)              /* (half the width of the one before as it is in memory) */
            w = 1 << (32 - __builtin_clz((unsigned)x->w - 1)) >> k;
        w = w ? (w + px - 1) / px : 1;
        h = (h + px - 1) / px;
        if (x->levels > 1) {
            w = w > 1 ? 1 << (32 - __builtin_clz((unsigned)w - 1)) : 1;
            h = h > 1 ? 1 << (32 - __builtin_clz((unsigned)h - 1)) : 1;
        }
        if (px == 4) {
            w = ALIGN(w, 8);
            h = ALIGN(h, 8);
        } else {
            w = ALIGN(w, x->levels > 1 ? 8 : 64);
            while (w * h < 64)
                w *= 2;
        }
        *pitch = w;
        *rows = h;
        if (k == l)
            return at;
        at += (size_t)w * h * block;
    }
}

/* Rows of blocks to tiles of 8x8, each tile's in the order x0 y0 x1 y1 x2 y2. */
static void tile_blocks(uint8_t *to, int pitch, int rows, const uint8_t *px, int w, int h, int block)
{
    static const uint8_t ord[8] = { 0, 1, 4, 5, 16, 17, 20, 21 };
    uint8_t t[64 * 16];
    int x, y, i, k;

    for (y = 0; y < rows; y += 8)
        for (x = 0; x < pitch; x += 8, to += 64 * block) {
            if (x >= w || y >= h)
                continue;
            memset(t, 0, sizeof(t));
            for (k = 0; k < 8 && y + k < h; k++)
                for (i = 0; i < 8 && x + i < w; i++)
                    memcpy(t + (ord[i] | ord[k] << 1) * block, px + ((size_t)(y + k) * w + x + i) * block, (size_t)block);
            memcpy(to, t, (size_t)(64 * block));        /* (in one go: this memory is slow in small pieces) */
        }
}

static void tex_level(GLint l, GLenum fmt, GLsizei w, GLsizei h, int block, const void *px)
{
    Texture *x = &texs[cx->tex[cx->unit]];
    int pitch, rows, y, n, p = block == 4 ? 1 : 4;
    size_t at;

    if (l == 0) {
        x->w = w;
        x->h = h;
        x->fmt = bc_format(fmt);
        x->linear = x->fmt == 10;
        at = level_at(x, x->levels > 1 ? x->levels - 1 : 0, block, &pitch, &rows);
        at += (size_t)pitch * rows * block;
        pthread_mutex_lock(&gpu_lock);
        block_put(x->b);
        x->b = block_get(at, M_FAST);
        pthread_mutex_unlock(&gpu_lock);
        level_at(x, 0, block, &pitch, &rows);
        x->pw = pitch * p;
        x->ph = rows * p;
    }
    at = level_at(x, l, block, &pitch, &rows);
    if (x->fmt != 10) {
        tile_blocks(x->b->p + at, pitch, rows, px, (w + 3) / 4, (h + 3) / 4, block);
        return;
    }
    n = (w + p - 1) / p * block;
    for (y = 0; y < (h + p - 1) / p; y++)
        memcpy(x->b->p + at + (size_t)y * pitch * block, (const char *)px + (size_t)y * n, (size_t)n);
}

static void APIENTRY x_glCompressedTexImage2D(GLenum t, GLint l, GLenum fmt, GLsizei w, GLsizei h, GLint border, GLsizei n, const void *px)
{
    tex_level(l, fmt, w, h, n / (((w + 3) / 4) * ((h + 3) / 4)), px);
}

static void APIENTRY x_glTexImage2D(GLenum t, GLint l, GLint ifmt, GLsizei w, GLsizei h, GLint border, GLenum f, GLenum ty, const void *px)
{
    tex_level(l, GL_RGBA8, w, h, 4, px);
}

/* A compressed picture (with its smaller sizes) put into the chip's memory by any thread, and the texture made of it
 * later. NULL: too little memory (the game needs some left). */
#define HD_LEAVE (768ul << 20)
static void *APIENTRY x_pcTexMake(GLenum fmt, GLsizei w, GLsizei h, GLsizei levels, GLsizei block, const void *px)
{
    Texture x = { .w = w, .h = h, .levels = levels, .fmt = bc_format(fmt) };
    Block *b = NULL;
    size_t at, n = 0;
    int l, pitch, rows;

    if (x.fmt == 10)
        return NULL;
    at = level_at(&x, levels - 1, block, &pitch, &rows);
    pthread_mutex_lock(&gpu_lock);
    if (mem_total + HD_LEAVE < sceKernelGetDirectMemorySize())
        b = block_try(at + (size_t)pitch * rows * block, M_FAST);
    pthread_mutex_unlock(&gpu_lock);
    for (l = 0; b && l < levels; l++) {
        int lw = ((w >> l ? w >> l : 1) + 3) / 4, lh = ((h >> l ? h >> l : 1) + 3) / 4;

        at = level_at(&x, l, block, &pitch, &rows);
        tile_blocks(b->p + at, pitch, rows, (const uint8_t *)px + n, lw, lh, block);
        n += (size_t)lw * lh * block;
    }
    return b;
}

static void APIENTRY x_pcTexTake(GLenum fmt, GLsizei w, GLsizei h, GLsizei levels, GLsizei block, void *made)
{
    Texture *x = &texs[cx->tex[cx->unit]];
    int pitch, rows;

    x->w = w;
    x->h = h;
    x->levels = levels;
    x->fmt = bc_format(fmt);
    x->linear = 0;
    level_at(x, 0, block, &pitch, &rows);
    x->pw = pitch * 4;
    x->ph = rows * 4;
    pthread_mutex_lock(&gpu_lock);
    block_put(x->b);
    x->b = made;
    pthread_mutex_unlock(&gpu_lock);
}

static void APIENTRY x_glGenerateMipmap(GLenum t) { }          /* (the sampler never leaves level 0) */
static void APIENTRY x_glGetTexImage(GLenum t, GLint l, GLenum f, GLenum ty, void *px) { LOG("glGetTexImage is missing\n"); }

static void APIENTRY x_glCopyImageSubData(GLuint s, GLenum st, GLint sl, GLint sx, GLint sy, GLint sz, GLuint d, GLenum dt, GLint dl,
                                          GLint dx, GLint dy, GLint dz, GLsizei w, GLsizei h, GLsizei n)
{
    Draw dr;
    int off[2] = { sx - dx, sy - dy };
    GLuint keep = cx->tex[0];

    if (w <= 0 || h <= 0)
        return;
    helper(&dr, prog_copy, off, texs[d].w, texs[d].h, dx, dy, w, h);
    target_color(&dr, &texs[d]);
    cx->tex[0] = s;
    cx->barrier |= B_ALL;
    draw(&dr);
    cx->barrier |= B_ALL;
    cx->tex[0] = keep;
}

/* targets */

static void APIENTRY x_glGenFramebuffers(GLsizei n, GLuint *v)
{
    while (n--)
        *v++ = name_new(&fbos[0].used, sizeof(fbos[0]), 16);
}

/* (OpenGL's rule: what was drawn into a target can be read once another one is bound) */
static void APIENTRY x_glBindFramebuffer(GLenum t, GLuint f)
{
    if (f != cx->fbo)
        cx->barrier |= B_ALL;
    cx->fbo = f;
}

static void APIENTRY x_glFramebufferTexture2D(GLenum t, GLenum at, GLenum tt, GLuint tex, GLint level)
{
    GLuint *to = at == GL_DEPTH_ATTACHMENT ? &fbos[cx->fbo].depth : &fbos[cx->fbo].color;

    if (*to != tex)
        cx->barrier |= B_ALL;
    *to = tex;
}

static GLenum APIENTRY x_glCheckFramebufferStatus(GLenum t) { return GL_FRAMEBUFFER_COMPLETE; }
static void APIENTRY x_glDrawBuffer(GLenum b) { }

static void set4(int *v, int a, int b, int c, int d) { v[0] = a; v[1] = b; v[2] = c; v[3] = d; }
static void APIENTRY x_glViewport(GLint x, GLint y, GLsizei w, GLsizei h) { set4(cx->vp, x, y, w, h); }
static void APIENTRY x_glScissor(GLint x, GLint y, GLsizei w, GLsizei h) { set4(cx->sc, x, y, w, h); }
static void APIENTRY x_glDepthFunc(GLenum f) { cx->dfunc = f; }
static void APIENTRY x_glDepthMask(GLboolean m) { cx->dmask = m; }

static void APIENTRY x_glColorMask(GLboolean r, GLboolean g, GLboolean b, GLboolean a)
{
    cx->cm[0] = r; cx->cm[1] = g; cx->cm[2] = b; cx->cm[3] = a;
}

static void APIENTRY x_glBlendFuncSeparate(GLenum s, GLenum d, GLenum sa, GLenum da) { cx->bsf = s; cx->bdf = d; cx->bsfa = sa; cx->bdfa = da; }
static void APIENTRY x_glBlendEquationSeparate(GLenum e, GLenum a) { cx->beq = e; cx->beqa = a; }
static void APIENTRY x_glPointSize(GLfloat s) { cx->point = s; }
static void APIENTRY x_glLineWidth(GLfloat s) { cx->line = s; }
static void APIENTRY x_glClearColor(GLfloat r, GLfloat g, GLfloat b, GLfloat a) { cx->clear[0] = r; cx->clear[1] = g; cx->clear[2] = b; cx->clear[3] = a; }

static void APIENTRY x_glClear(GLbitfield m)    /* (only the TV picture is ever cleared) */
{
    Draw d;

    helper(&d, prog_fill, cx->clear, OUT_W, OUT_H, 0, 0, OUT_W, OUT_H);
    out_target(&d);
    draw(&d);
}

static void APIENTRY x_glGenVertexArrays(GLsizei n, GLuint *v)
{
    while (n--)
        *v++ = (GLuint)__atomic_add_fetch(&nvao, 1, __ATOMIC_RELAXED);
}

static void APIENTRY x_glBindVertexArray(GLuint v) { cx->vao = v; }
static void APIENTRY x_glEnableVertexAttribArray(GLuint i) { vaos[cx->vao][i].on = 1; }

static void APIENTRY x_glVertexAttribPointer(GLuint i, GLint n, GLenum t, GLboolean nrm, GLsizei stride, const void *off)
{
    static const size_t layout[] = { GCN_VERT };        /* the stride, then each offset: part of the chip's code */

    if ((size_t)stride != layout[0] || (size_t)off != layout[i + 1])
        rt_fatal("The chip code is for another vertex layout", "%u: %d, %zu", i, stride, (size_t)off);
    vaos[cx->vao][i] = (Attrib){ cx->array_buf, vaos[cx->vao][i].on, n, (size_t)stride, (size_t)off };
}

static void APIENTRY x_glVertexAttribIPointer(GLuint i, GLint n, GLenum t, GLsizei stride, const void *off)
{
    x_glVertexAttribPointer(i, n, t, 0, stride, off);
}

static uint32_t depth_func(GLenum f) { return f - GL_NEVER; }   /* (the same order) */

/* (looking for faults) the settings and the first corners of a game draw, as pc_gs_gl.inc's SLIST and GlVert have them */
static void look_draw(const Draw *d)
{
    const Buffer *vb = &bufs[vaos[cx->vao][0].buf];
    const uint32_t *v, *r, *e, *ix;
    uint32_t last = ~0u, i;
    char t[500];
    int k, n, shown = 0;

    if (strcmp(d->p->name, "s23") || !d->index || !vb->b || !bufs[cx->ssbo[6]].b)
        return;
    v = (const uint32_t *)vb->b->p + (size_t)d->first * 14;
    ix = (const uint32_t *)d->index;
    r = (const uint32_t *)((uint8_t *)bufs[cx->ssbo[6]].b->p + cx->ssbo_off[6]);
    for (i = 0; i < d->count && shown < 8; i += 6) {
        const uint32_t *c = v + ix[i] * 14;
        const float *f = (const float *)c, *g = (const float *)(v + ix[i + 1] * 14), *h = (const float *)(v + ix[i + 2] * 14);

        if (c[3] == last && d->count > 60)
            continue;
        last = c[3];
        shown++;
        LOG("  from corner %u: %g,%g z %x colour %g %g %g %g fog %g stq %g %g %g uv %g %g; %g,%g %g,%g set %u\n", i, f[0], f[1], c[2],
            f[4], f[5], f[6], f[7], f[11], f[8], f[9], f[10], f[12], f[13], g[0], g[1], h[0], h[1], last);
        e = r + last * 64;
        for (k = n = 0; k < 64 && n < 480; k++)
            n += snprintf(t + n, sizeof(t) - n, "%d%s", (int)e[k], k % 4 == 3 ? " | " : " ");
        LOG("    %s\n", t);
    }
}

static void draw_game(GLenum prim, GLint first, GLsizei count, uint64_t index)
{
    Program *p = &progs[cx->prog];
    Draw d;
    int fw, fh, i;

    if (count <= 0)
        return;
    memset(&d, 0, sizeof(d));
    d.p = cx->blend && p->p[1] ? p->p[1] : p->p[0];
    d.uni = p->uni;
    d.prim = prim;
    d.first = (uint32_t)first;
    d.count = (uint32_t)count;
    d.index = index;
    d.va = vaos[cx->vao];
    if (cx->fbo) {
        const Fbo *f = &fbos[cx->fbo];

        fw = fh = 16384;
        if (f->color) {
            target_color(&d, &texs[f->color]);
            fw = texs[f->color].w;
            fh = texs[f->color].h;
        }
        if (f->depth) {
            d.z = &texs[f->depth];
            fw = d.z->w < fw ? d.z->w : fw;
            fh = d.z->h < fh ? d.z->h : fh;
        }
    } else {
        out_target(&d);
        fw = OUT_W;
        fh = OUT_H;
    }
    memcpy(d.vp, cx->vp, sizeof(d.vp));
    set4(d.sc, 0, 0, fw, fh);
    if (cx->scissor)
        for (i = 0; i < 2; i++) {
            int a = cx->sc[i] < 0 ? 0 : cx->sc[i], b = cx->sc[i] + cx->sc[i + 2], lim = i ? fh : fw;

            b = b > lim ? lim : b;
            if (b <= a)
                return;
            d.sc[i] = a;
            d.sc[i + 2] = b - a;
        }
    d.mask = (uint32_t)(!!cx->cm[0] | !!cx->cm[1] << 1 | !!cx->cm[2] << 2 | !!cx->cm[3] << 3);
    if (cx->blend)
        d.blend = blend_factor(cx->bsf) | blend_eq(cx->beq) << 5 | blend_factor(cx->bdf) << 8 | blend_factor(cx->bsfa) << 16 |
            blend_eq(cx->beqa) << 21 | blend_factor(cx->bdfa) << 24 | 1u << 29 | 1u << 30;
    if (cx->depth_test)
        d.depth = 2 | (cx->dmask ? 4 : 0) | depth_func(cx->dfunc) << 4;
    if (trace > 0)
        look_draw(&d);
    draw(&d);
}

static void APIENTRY x_glDrawArrays(GLenum prim, GLint first, GLsizei count) { draw_game(prim, first, count, 0); }

static void APIENTRY x_glDrawElementsBaseVertex(GLenum prim, GLsizei count, GLenum type, const void *off, GLint base)
{
    draw_game(prim, base, count, (uint64_t)bufs[vao_elem[cx->vao]].b->p + (size_t)off);
}

/* fences */

static GLsync APIENTRY x_glFenceSync(GLenum c, GLbitfield f)
{
    GLsync s = calloc(1, sizeof(*s));

    if (cx->open) {
        s->next = cx->syncs;
        cx->syncs = s;
    } else {
        s->seq = cx->cb[cx->cur].seq;
    }
    return s;
}

static GLenum APIENTRY x_glClientWaitSync(GLsync s, GLbitfield f, GLuint64 ns)
{
    if (!s->seq && (f & GL_SYNC_FLUSH_COMMANDS_BIT))
        submit();
    if (s->seq && *label >= s->seq)
        return GL_ALREADY_SIGNALED;
    if (!ns || !s->seq)
        return GL_TIMEOUT_EXPIRED;
    wait_seq(s->seq);
    return GL_CONDITION_SATISFIED;
}

static void APIENTRY x_glWaitSync(GLsync s, GLbitfield f, GLuint64 ns) { }     /* (one queue, in order) */

static void APIENTRY x_glDeleteSync(GLsync s)
{
    if (!s)
        return;
    pthread_mutex_lock(&gpu_lock);
    if (s->seq)
        free(s);
    else
        s->dead = 1;
    pthread_mutex_unlock(&gpu_lock);
}

static void APIENTRY x_glClipControl(GLenum o, GLenum d) { }   /* (as the renderer asks: row 0 at the top, depth 0..1) */

static const struct { const char *name; void *f; } funcs[] = {
#define F(n) { #n, (void *)x_##n },
    F(glGetString) F(glGetError) F(glEnable) F(glFinish) F(glGenBuffers) F(glBindBuffer) F(glBufferData) F(glBufferSubData)
    F(glGetBufferSubData) F(glBindBufferBase) F(glBindBufferRange) F(glGetIntegerv) F(glCopyBufferSubData) F(glCreateShader)
    F(glShaderSource) F(glCompileShader) F(glGetShaderiv) F(glGetShaderInfoLog) F(glDeleteShader) F(glCreateProgram)
    F(glAttachShader) F(glLinkProgram) F(glGetProgramiv) F(glGetProgramInfoLog) F(glUseProgram) F(glGetUniformLocation)
    F(glUniform1uiv) F(glDispatchCompute) F(glMemoryBarrier) F(glDisable) F(glGenTextures) F(glBindTexture) F(glTexStorage2D)
    F(glTexParameteri) F(glDeleteTextures) F(glActiveTexture) F(glGenFramebuffers) F(glBindFramebuffer) F(glFramebufferTexture2D)
    F(glCheckFramebufferStatus) F(glDrawBuffer) F(glViewport) F(glScissor) F(glDepthFunc) F(glDepthMask) F(glColorMask)
    F(glBlendFuncSeparate) F(glBlendEquationSeparate) F(glGenVertexArrays) F(glBindVertexArray) F(glVertexAttribPointer)
    F(glVertexAttribIPointer) F(glEnableVertexAttribArray) F(glDrawArrays) F(glDrawElementsBaseVertex) F(glFenceSync) F(glClientWaitSync) F(glDeleteSync)
    F(glFlush) F(glUniform1iv) F(glUniform1i) F(glProgramUniform2ui) F(glPointSize) F(glCopyImageSubData) F(glWaitSync)
    F(glClearColor) F(glClear) F(glTexSubImage2D) F(glUniform4fv) F(glGenerateMipmap) F(glGetTexImage) F(glLineWidth)
    F(glClipControl) F(glTextureBarrier) F(pcStream) F(glCompressedTexImage2D) F(glTexImage2D) F(pcTexMake) F(pcTexTake)
#undef F
};

void *SDL_GL_GetProcAddress(const char *name)
{
    size_t i;

    for (i = 0; i < sizeof(funcs) / sizeof(funcs[0]); i++)
        if (!strcmp(funcs[i].name, name))
            return funcs[i].f;
    return NULL;
}

/* ---- start, window ---- */

/* The chip's memory, the shaders and the TV picture. 0: the CPU must draw. */
static int gpu_start(void)
{
    OrbisVideoOutBufferAttribute attr;
    size_t each = ALIGN((size_t)OUT_W * ALIGN(OUT_H, 8) * 4, 0x10000ul);
    uint8_t *m;
    FILE *f;
    void *v[NOUT];
    int i, r;

    label = map_direct(0x200000, M_CPU);
    if (!label) {
        LOG("no memory at %llx\n", (unsigned long long)win_next);
        return 0;
    }
    label[0] = label[1] = 0;
    pthread_mutex_lock(&gpu_lock);
    test = getenv("XENO_PS4_GPU_TEST") ? atoi(getenv("XENO_PS4_GPU_TEST")) : 0;
    if (getenv("XENO_PS4_GPU_TRACE"))
        sscanf(getenv("XENO_PS4_GPU_TRACE"), "%d,%d", &trace_n, &trace_at);
    blank = block_get(64 * 8 * 4, M_FAST);
    memset(blank->p, 0, 64 * 8 * 4);
    code = block_get(GCN_CODE_SIZE, M_FAST);
    pthread_mutex_unlock(&gpu_lock);
    f = fopen("/app0/gcn_shaders.bin", "rb");
    if (!f || fread(code->p, 1, GCN_CODE_SIZE, f) != GCN_CODE_SIZE) {
        LOG("gcn_shaders.bin cannot be read\n");
        return 0;
    }
    fclose(f);
    m = map_direct(each * NOUT, M_FAST);
    if (!m || scr_video < 0)
        return 0;
    for (i = 0; i < NOUT; i++)
        v[i] = out_px[i] = (uint32_t *)(m + each * i);
    memset(m, 0, each * NOUT);
    memset(&attr, 0, sizeof(attr));
    sceVideoOutSetBufferAttribute(&attr, 0x80000000, ORBIS_VIDEO_OUT_TILING_MODE_LINEAR, 0, OUT_W, OUT_H, OUT_W);
    r = sceVideoOutRegisterBuffers(scr_video, SCR_NFB, v, NOUT, &attr);
    if (r < 0) {
        LOG("the 1920x1080 picture was refused: %08x\n", (unsigned)r);
        return 0;
    }
    for (i = 0; i < NPROGS; i++) {
        if (!strcmp(gcn_progs[i].name, "copy"))
            prog_copy = &gcn_progs[i];
        if (!strcmp(gcn_progs[i].name, "fill"))
            prog_fill = &gcn_progs[i];
    }
    LOG("%d programs, code at %p, pictures at %p\n", NPROGS, code->p, m);
    return prog_copy && prog_fill;
}

int SDL_GL_SetAttribute(SDL_GLattr a, int v) { return 0; }
void SDL_GL_ResetAttributes(void) { }
SDL_bool SDL_GL_ExtensionSupported(const char *n) { return SDL_FALSE; }
int SDL_GL_SetSwapInterval(int n) { return 0; }

int SDL_GetDesktopDisplayMode(int i, SDL_DisplayMode *m)
{
    memset(m, 0, sizeof(*m));
    m->w = OUT_W;
    m->h = OUT_H;
    return 0;
}

void SDL_GL_GetDrawableSize(SDL_Window *w, int *dw, int *dh) { *dw = OUT_W; *dh = OUT_H; }

int SDL_GL_MakeCurrent(SDL_Window *w, SDL_GLContext c)
{
    if (!c && cx)
        submit();
    cx = c;
    return 0;
}

SDL_GLContext SDL_GL_CreateContext(SDL_Window *w)
{
    static int tried;
    Ctx *c;

    if (!tried) {
        tried = 1;
        gpu_ok = gpu_start();
    }
    if (!gpu_ok || nctx == 4)
        return NULL;
    c = calloc(1, sizeof(*c));
    c->point = c->line = 1;
    c->dmask = 1;
    c->cm[0] = c->cm[1] = c->cm[2] = c->cm[3] = 1;
    c->dfunc = GL_LESS;
    ctxs[nctx++] = c;
    SDL_GL_MakeCurrent(w, c);
    return c;
}

void SDL_GL_DeleteContext(SDL_GLContext c) { }

/* ---- showing the pictures in a steady beat ----
 *
 * The game makes a picture every second refresh by its own clock. That clock and the TV's drift
 * against each other, and while a picture gets ready close to a refresh, handing it over at once
 * shows it for one refresh and the next for three: 30 pictures a second that stutter. So each one
 * keeps its two refreshes, and only goes earlier when another is waiting behind it already (menus
 * with 60 a second, catching up). */
#define REFRESH 16683                   /* microseconds */
int wait_vblank(int h) __asm__("sceVideoOutWaitVblank");        /* (void in the header) */
int vblank_status(int h, uint64_t *count_first) __asm__("sceVideoOutGetVblankStatus");
int set_prio(OrbisPthread t, int prio) __asm__("scePthreadSetprio");
static pthread_mutex_t beat_lock = PTHREAD_MUTEX_INITIALIZER;
static int beat_q[NOUT], beat_n;        /* waiting, oldest first */
static uint64_t beat_at;                /* when the last refresh was */
static unsigned beat_now, beat_shown;   /* refreshes so far; the one the last picture goes (or went) on at */
static unsigned beat_held[4];           /* pictures that stayed for 1, 2, 3, more refreshes */
static unsigned beat_wait_max;          /* the most pictures that waited at once */
static int beat_on;

/* beat_lock held; early: right after a refresh, so it is certain to be on at the next one */
static void beat_try(int early)
{
    unsigned held = beat_now + 1 - beat_shown;
    int i;

    if (!beat_n || (int)held < 1 || (held < 2 && beat_n < 2))
        return;
    if (!early && sceKernelGetProcessTime() - beat_at > REFRESH - 2000)
        return;                         /* too close to call: the next refresh's turn */
    if (sceVideoOutSubmitFlip(scr_video, SCR_NFB + beat_q[0], ORBIS_VIDEO_OUT_FLIP_VSYNC, 0) < 0)
        return;
    beat_shown = beat_now + 1;
    beat_held[held > 3 ? 3 : held - 1]++;
    for (i = 1; i < beat_n; i++)
        beat_q[i - 1] = beat_q[i];
    beat_n--;
}

/* Waits for the next refresh. sceVideoOutWaitVblank is meant to do that; where it wakes at every second
 * one only (the emulator does, and pictures then queue up), the refresh counter is watched instead. */
static void beat_wait(void)
{
    static uint64_t last, count;
    static int late, watch;
    uint64_t st[16] = { 0 }, t;         /* (the first is the count; the rest is more room than it needs) */
    int i;

    if (!watch) {
        if (wait_vblank(scr_video) < 0)
            sceKernelUsleep(REFRESH);
        t = sceKernelGetProcessTime();
        late = last && t - last > REFRESH * 3 / 2 ? late + 1 : late > 0 ? late - 1 : 0;
        last = t;
        if (late < 20)
            return;
        late = 0;
        if (vblank_status(scr_video, st) < 0)
            return;
        count = st[0];
        sceKernelUsleep(REFRESH * 2);
        if (vblank_status(scr_video, st) < 0 || st[0] - count < 1 || st[0] - count > 4)
            return;                     /* not a counter to go by */
        watch = 1;
        LOG("refreshes are missed: watching their counter\n");
    }
    t = sceKernelGetProcessTime();
    if (beat_at + REFRESH - 300 > t && beat_at + REFRESH - 300 - t < REFRESH)
        sceKernelUsleep((unsigned)(beat_at + REFRESH - 300 - t));
    for (i = 0; i < 200; i++) {
        if (vblank_status(scr_video, st) < 0 || st[0] != count)
            break;
        sceKernelUsleep(150);
    }
    count = st[0];
}

static void *beat_thread(void *arg)
{
    ps4_thread_role(THREAD_BEAT, 0);
    LOG("the beat thread goes first: %x\n", (unsigned)set_prio(scePthreadSelf(), 400));     /* (700 is ordinary); it nearly always sleeps */
    for (;;) {
        uint64_t t;

        rt_park();
        beat_wait();
        t = sceKernelGetProcessTime();
        pthread_mutex_lock(&beat_lock);
        /* (one that was missed counts as well) */
        beat_now += beat_at && t - beat_at > REFRESH * 3 / 2 ? (unsigned)((t - beat_at + REFRESH / 2) / REFRESH) : 1;
        beat_at = t;
        beat_try(1);
        pthread_mutex_unlock(&beat_lock);
    }
    return arg;
}

/* A finished picture; comes back when the next buffer is free to draw into. */
static void beat_put(int k)
{
    int i, left;

    if (!beat_on) {
        pthread_t t;

        beat_on = !(test & 16) && ps4_pthread_create(&t, NULL, beat_thread, NULL) == 0 ? 1 : -1;
    }
    if (beat_on < 0) {
        for (i = 0; i < 40 && sceVideoOutIsFlipPending(scr_video) > 1; i++)
            sceKernelUsleep(500);
        sceVideoOutSubmitFlip(scr_video, SCR_NFB + k, ORBIS_VIDEO_OUT_FLIP_VSYNC, 0);
        return;
    }
    pthread_mutex_lock(&beat_lock);
    beat_q[beat_n++] = k;
    beat_try(0);
    if ((unsigned)beat_n > beat_wait_max)
        beat_wait_max = (unsigned)beat_n;
    pthread_mutex_unlock(&beat_lock);
    for (;;) {
        pthread_mutex_lock(&beat_lock);
        left = beat_n;
        pthread_mutex_unlock(&beat_lock);
        if (left + sceVideoOutIsFlipPending(scr_video) <= NOUT - 2)     /* and one is on the TV */
            return;
        rt_park();
        sceKernelUsleep(500);
    }
}

/* A line in the log every two seconds: where the time goes. load: the game's
 * own counters (pc_video.c), in processor ticks. */
static unsigned long long load[9];
static unsigned load_frames, load_moved, load_gap;

void ps4_load_note(unsigned frames, const unsigned long long *v)
{
    unsigned now = (unsigned)(sceKernelGetProcessTime() / 1000);

    memcpy(load, v, sizeof(load));
    if (frames != load_frames) {
        if (load_moved && now - load_moved > load_gap)
            load_gap = now - load_moved;
        load_moved = now;
        load_frames = frames;
    }
}

static void report(void)
{
    static uint64_t t0, busy0, clock0, shown;
    static unsigned long long l0[9];
    static unsigned f0;
    uint64_t t = sceKernelGetProcessTime(), busy = chip_busy, clock = 0;
    double s = (t - t0) / 1e6, f, tick_ms = (load[4] - l0[4]) / (s * 1000);
    int i;

    shown++;
    if (t - t0 < 2000000)
        return;
    for (i = 0; i < NCB; i++)
        if (cx->cb[i].clock && cx->cb[i].clock[1] > clock)
            clock = cx->cb[i].clock[1];
    f = load_frames - f0 ? load_frames - f0 : 1;
    if (t0)
        LOG("time %.0f: game %.1f shown %.1f fps, longest gap %u ms, held for 1/2/3/more refreshes %u/%u/%u/%u, waiting %u, disc %.0f ms | chip busy %.0f%% | per frame: draws %.0f sets %.0f stops %.0f full %.0f programs %.0f sent %.1f mem %zu MB | "
            "ms per frame, busy: lists %.1f 3D %.1f drawing %.1f (any wait for the chip included); waiting for the chip %.1f, for room %.1f %.1f; show %.1f\n",
            t / 1e6, (load_frames - f0) / s, shown / s, load_gap, beat_held[0], beat_held[1], beat_held[2], beat_held[3], beat_wait_max, (load[5] - l0[5]) / tick_ms, clock > clock0 ? 100.0 * (busy - busy0) / (clock - clock0) : 0.0,
            stats.draws / f, stats.rolls / f, stats.stops / f, stats.barriers / f, stats.runs / f, stats.submits / f, mem_total >> 20,
#define MS(k) ((load[k] - l0[k]) / f / tick_ms)
            MS(1) - MS(7), MS(4) - MS(6) - MS(2), MS(4) - MS(8), stats.wait / f / 1e3, MS(7), MS(2), MS(3));
#undef MS
    memset(beat_held, 0, sizeof(beat_held));
    beat_wait_max = 0;
    memset(&stats, 0, sizeof(stats));
    memcpy(l0, load, sizeof(l0));
    t0 = t;
    f0 = load_frames;
    busy0 = busy;
    clock0 = clock;
    shown = load_gap = 0;
}

void SDL_GL_SwapWindow(SDL_Window *w)
{
    int i;

    rt_park();
    if (hd_new.mark && hd_new.since && sceKernelGetProcessTime() - hd_new.since > 10000000) {
        rt_mark(hd_new.mark, 0);        /* ten seconds with HD: it works */
        hd_new.mark = NULL;
        LOG("HD: works\n");
    }
    report();
    if (test & 1) {                     /* a magenta square by the chip, top left */
        static const float magenta[4] = { 1, 0, 1, 1 };
        Draw d;

        helper(&d, prog_fill, magenta, OUT_W, OUT_H, 0, 0, 300, 300);
        out_target(&d);
        draw(&d);
    }
    if (test & 4) {                     /* every picture the chip draws into, next to each other */
        int k = 0, t;

        for (t = 1; t < NTEX && k < 4; t++) {
            int x = k % 2 * 700, y = k / 2 * 540, off[2] = { -x, -y };
            GLuint keep = cx->tex[0];
            Draw d;

            if (!texs[t].b)
                continue;
            k++;
            if ((test & 8) && !texs[t].depth && !texs[t].linear) {      /* (after painting a part of it) */
                static const float orange[4] = { 1, 0.5f, 0, 1 };

                helper(&d, prog_fill, orange, texs[t].w, texs[t].h, 50, 50, 100, 200);
                target_color(&d, &texs[t]);
                draw(&d);
            }
            helper(&d, prog_copy, off, OUT_W, OUT_H, x, y, 690, 530);
            out_target(&d);
            cx->tex[0] = t;
            cx->barrier |= B_ALL;
            draw(&d);
            cx->tex[0] = keep;
        }
    }
    wait_seq(submit());
    if (test & 2)                       /* a green one by the CPU, below it */
        for (i = 0; i < 300 * 300; i++)
            out_px[out_cur][(i / 300 + 400) * OUT_W + i % 300] = 0xFF00FF00;
    speed_draw(out_px[out_cur], OUT_W, OUT_H);
    beat_put(out_cur);
    pthread_mutex_lock(&gpu_lock);
    sceGnmSubmitDone();                 /* the system ends apps that do not say this now and then */
    pthread_mutex_unlock(&gpu_lock);
    out_cur = (out_cur + 1) % NOUT;
    if (trace_n && trace_at-- == 0)
        trace = trace_n;
}
