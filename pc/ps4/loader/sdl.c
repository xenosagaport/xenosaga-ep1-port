/*
 * PS4 loader: the few SDL2 calls the platform layer makes (pc_video.c,
 * pc_movie.c, pc_theatre_ui.c, pc_buttons.c, pc_spu2.c), on the PS4's own
 * screen, pad and sound libraries. Not an SDL port: one window (the whole
 * screen, 1280x720), textures that are copied opaque with scaling, one pad,
 * one 48 kHz stereo output.
 */
#include <SDL2/SDL.h>
#include <emmintrin.h>
#include <math.h>
#include <orbis/AudioOut.h>
#include <orbis/Pad.h>
#include <orbis/UserService.h>
#include <orbis/libkernel.h>
#include <pthread.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

#include "ps4_boot.h"
#include "../include/ps4_compat.h"
#include "runtime.h"

struct SDL_Texture { int w, h; uint32_t *px; };
static int window, renderer, pad_obj;       /* only their addresses are used */
static int logical_w, logical_h;
static uint32_t draw_color = 0xff000000u;

int SDL_Init(Uint32 f) { (void)f; return 0; }
int SDL_InitSubSystem(Uint32 f) { (void)f; return 0; }
Uint32 SDL_WasInit(Uint32 f) { return f; }
const char *SDL_GetError(void) { return "not available on this console"; }
SDL_bool SDL_SetHint(const char *n, const char *v) { (void)n; (void)v; return SDL_TRUE; }
Uint32 SDL_GetTicks(void) { return (Uint32)(sceKernelGetProcessTime() / 1000); }
void SDL_Delay(Uint32 ms) { sceKernelUsleep(ms * 1000); }

float SDL_ceilf(float x) { return ceilf(x); }
float SDL_floorf(float x) { return floorf(x); }
float SDL_fabsf(float x) { return fabsf(x); }
float SDL_sqrtf(float x) { return sqrtf(x); }

/* ---- screen ---- */

SDL_Window *SDL_CreateWindow(const char *t, int x, int y, int w, int h, Uint32 f) { return scr_back() ? (SDL_Window *)&window : NULL; }
Uint32 SDL_GetWindowFlags(SDL_Window *w) { (void)w; return SDL_WINDOW_FULLSCREEN; }
int SDL_SetWindowFullscreen(SDL_Window *w, Uint32 f) { (void)w; (void)f; return 0; }
void SDL_HideWindow(SDL_Window *w) { (void)w; }
int SDL_ShowCursor(int on) { return on; }
SDL_Renderer *SDL_CreateRenderer(SDL_Window *w, int i, Uint32 f) { (void)w; (void)i; (void)f; return (SDL_Renderer *)&renderer; }
int SDL_RenderSetLogicalSize(SDL_Renderer *r, int w, int h) { (void)r; logical_w = w; logical_h = h; return 0; }
void SDL_RenderGetLogicalSize(SDL_Renderer *r, int *w, int *h) { (void)r; if (w) *w = logical_w; if (h) *h = logical_h; }
int SDL_GetRendererOutputSize(SDL_Renderer *r, int *w, int *h) { (void)r; if (w) *w = FB_W; if (h) *h = FB_H; return 0; }

SDL_Texture *SDL_CreateTexture(SDL_Renderer *r, Uint32 fmt, int access, int w, int h)
{
    SDL_Texture *t = malloc(sizeof(*t));

    if (t) {
        t->w = w;
        t->h = h;
        t->px = calloc((size_t)w * h + 4, 4);
        if (!t->px) {
            free(t);
            t = NULL;
        }
    }
    return t;
}

void SDL_DestroyTexture(SDL_Texture *t)
{
    if (t) {
        free(t->px);
        free(t);
    }
}

int SDL_UpdateTexture(SDL_Texture *t, const SDL_Rect *r, const void *px, int pitch)
{
    int x = r ? r->x : 0, y = r ? r->y : 0, w = r ? r->w : t->w, h = r ? r->h : t->h, i;

    for (i = 0; i < h; i++)
        memcpy(t->px + (size_t)(y + i) * t->w + x, (const char *)px + (size_t)i * pitch, (size_t)w * 4);
    return 0;
}

int SDL_SetRenderDrawColor(SDL_Renderer *r, Uint8 cr, Uint8 cg, Uint8 cb, Uint8 ca)
{
    draw_color = 0xff000000u | (uint32_t)cr << 16 | (uint32_t)cg << 8 | cb;
    return 0;
}

int SDL_RenderClear(SDL_Renderer *r)
{
    uint32_t *fb = scr_back();
    int i;

    for (i = 0; fb && i < FB_W * FB_H; i++)
        fb[i] = draw_color;
    return 0;
}

/* One output row: the two source rows blended (fy/128), then across. Source
 * bytes R,G,B,A, screen bytes B,G,R,A. */
static void scale_row(uint32_t *out, int n, const uint32_t *a, const uint32_t *b, int fy, const int *sx,
                      const uint16_t *fx)
{
    const __m128i zero = _mm_setzero_si128(), wy1 = _mm_set1_epi16((short)fy), wy0 = _mm_set1_epi16((short)(128 - fy));
    int i;

    for (i = 0; i < n; i++) {
        __m128i p = _mm_unpacklo_epi8(_mm_loadl_epi64((const __m128i *)(a + sx[i])), zero);
        __m128i q = _mm_unpacklo_epi8(_mm_loadl_epi64((const __m128i *)(b + sx[i])), zero);
        __m128i w, v;

        v = _mm_srli_epi16(_mm_add_epi16(_mm_mullo_epi16(p, wy0), _mm_mullo_epi16(q, wy1)), 7);
        w = _mm_unpacklo_epi64(_mm_set1_epi16((short)(128 - fx[i])), _mm_set1_epi16((short)fx[i]));
        v = _mm_mullo_epi16(v, w);
        v = _mm_srli_epi16(_mm_add_epi16(v, _mm_unpackhi_epi64(v, v)), 7);
        v = _mm_shufflelo_epi16(v, _MM_SHUFFLE(3, 0, 1, 2));
        out[i] = (uint32_t)_mm_cvtsi128_si32(_mm_packus_epi16(v, v)) | 0xff000000u;
    }
}

int SDL_RenderCopy(SDL_Renderer *r, SDL_Texture *t, const SDL_Rect *src, const SDL_Rect *dst)
{
    static int sx[FB_W];
    static uint16_t fx[FB_W];
    uint32_t *fb = scr_back();
    double scale = 1, ox = 0, oy = 0;
    int x0, y0, x1, y1, x, y, lw = logical_w ? logical_w : FB_W, lh = logical_h ? logical_h : FB_H;
    SDL_Rect d;

    if (!fb || !t)
        return -1;
    if (logical_w) {                    /* logical size: scaled to fit, centred */
        scale = (double)FB_W / lw < (double)FB_H / lh ? (double)FB_W / lw : (double)FB_H / lh;
        ox = (FB_W - lw * scale) / 2;
        oy = (FB_H - lh * scale) / 2;
    }
    if (dst)
        d = *dst;
    else
        d = (SDL_Rect){ 0, 0, lw, lh };
    d = (SDL_Rect){ (int)(ox + d.x * scale + 0.5), (int)(oy + d.y * scale + 0.5), (int)(d.w * scale + 0.5),
                    (int)(d.h * scale + 0.5) };
    if (d.w <= 0 || d.h <= 0)
        return 0;
    x0 = d.x < 0 ? 0 : d.x;
    y0 = d.y < 0 ? 0 : d.y;
    x1 = d.x + d.w > FB_W ? FB_W : d.x + d.w;
    y1 = d.y + d.h > FB_H ? FB_H : d.y + d.h;
    for (x = x0; x < x1; x++) {
        double s = (x - d.x + 0.5) * t->w / d.w - 0.5;

        s = s < 0 ? 0 : s > t->w - 1.01 ? (t->w > 1 ? t->w - 1.01 : 0) : s;
        sx[x] = (int)s;
        fx[x] = (uint16_t)((s - (int)s) * 128);
    }
    for (y = y0; y < y1; y++) {
        double s = (y - d.y + 0.5) * t->h / d.h - 0.5;
        int iy;

        s = s < 0 ? 0 : s > t->h - 1.01 ? (t->h > 1 ? t->h - 1.01 : 0) : s;
        iy = (int)s;
        scale_row(fb + y * FB_W + x0, x1 - x0, t->px + (size_t)iy * t->w,
                  t->px + (size_t)(iy + (t->h > 1)) * t->w, (int)((s - iy) * 128), sx + x0, fx + x0);
    }
    return 0;
}

/* The speed in the corner (PS4_SPEED=0 in ep1.ini hides it): the game's own
 * frames per second, and the PS2 vertical blanks, 60 at full speed. */
static char speed[40];

void ps4_speed_note(unsigned game_frames, unsigned vblanks, void (*dump)(void))
{
    static unsigned g0, v0;
    static uint64_t t0, moved;
    static unsigned last, limit;
    uint64_t t = sceKernelGetProcessTime();

    if (!limit)
        limit = getenv("PS4_STALL") ? (unsigned)atoi(getenv("PS4_STALL")) : 30;
    if (game_frames != last || !moved) {
        last = game_frames;
        moved = t;
    } else if (t - moved > limit * 1000000ull) {
        dump();
        rt_fatal("The game is not moving", "no new picture for %u seconds", limit);
    }
    if (t - t0 < 1000000)
        return;
    if (t0) {
        double s = (t - t0) / 1e6;

        snprintf(speed, sizeof(speed), "%.0f fps  speed %.0f%%", (game_frames - g0) / s, (vblanks - v0) / s / 0.6);
    }
    t0 = t;
    g0 = game_frames;
    v0 = vblanks;
}

void speed_draw(uint32_t *p, int w, int h)
{
    static int on = -1;

    if (on < 0)
        on = !getenv("PS4_SPEED") || atoi(getenv("PS4_SPEED"));
    if (on && p && speed[0]) {
        scr_text_on(p, w, h, 11, h - 29, speed, 0x000000);
        scr_text_on(p, w, h, 10, h - 30, speed, 0xffe060);
    }
}

void SDL_RenderPresent(SDL_Renderer *r)
{
    rt_park();
    speed_draw(scr_back(), FB_W, FB_H);
    scr_present();
}

/* ---- pad ---- */

static int pad = -1;
static OrbisPadData pad_state;
static int pad_announced;

static void pad_open(void)
{
    if (pad < 0) {
        scePadInit();
        pad = scePadOpen(scr_user, 0, 0, NULL);
    }
}

uint32_t rt_pad_buttons(void)
{
    OrbisPadData d;

    pad_open();
    if (pad < 0 || scePadReadState(pad, &d) != 0 || !d.connected)
        return 0;
    /* the left stick counts as the arrows */
    return d.buttons | (d.leftStick.y < 50 ? ORBIS_PAD_BUTTON_UP : 0) | (d.leftStick.y > 205 ? ORBIS_PAD_BUTTON_DOWN : 0) |
           (d.leftStick.x < 50 ? ORBIS_PAD_BUTTON_LEFT : 0) | (d.leftStick.x > 205 ? ORBIS_PAD_BUTTON_RIGHT : 0);
}

int SDL_PollEvent(SDL_Event *e)
{
    if (!pad_announced) {               /* the one pad "arrives" at the first poll */
        pad_announced = 1;
        pad_open();
        if (pad >= 0) {
            memset(e, 0, sizeof(*e));
            e->type = SDL_CONTROLLERDEVICEADDED;
            return 1;
        }
    }
    if (pad >= 0 && scePadReadState(pad, &pad_state) != 0)
        pad_state.buttons = 0;
    return 0;
}

int SDL_NumJoysticks(void) { return pad >= 0; }
SDL_bool SDL_IsGameController(int i) { return i == 0 && pad >= 0 ? SDL_TRUE : SDL_FALSE; }
SDL_GameController *SDL_GameControllerOpen(int i) { return pad >= 0 ? (SDL_GameController *)&pad_obj : NULL; }
void SDL_GameControllerClose(SDL_GameController *c) { (void)c; }
const char *SDL_GameControllerName(SDL_GameController *c) { (void)c; return "DUALSHOCK 4"; }
SDL_Joystick *SDL_GameControllerGetJoystick(SDL_GameController *c) { return (SDL_Joystick *)c; }
SDL_JoystickID SDL_JoystickInstanceID(SDL_Joystick *j) { (void)j; return 0; }

static const struct { const char *name; uint32_t bit; } buttons[SDL_CONTROLLER_BUTTON_MAX] = {
    [SDL_CONTROLLER_BUTTON_A] = { "a", ORBIS_PAD_BUTTON_CROSS },
    [SDL_CONTROLLER_BUTTON_B] = { "b", ORBIS_PAD_BUTTON_CIRCLE },
    [SDL_CONTROLLER_BUTTON_X] = { "x", ORBIS_PAD_BUTTON_SQUARE },
    [SDL_CONTROLLER_BUTTON_Y] = { "y", ORBIS_PAD_BUTTON_TRIANGLE },
    [SDL_CONTROLLER_BUTTON_BACK] = { "back", ORBIS_PAD_BUTTON_TOUCH_PAD },
    [SDL_CONTROLLER_BUTTON_START] = { "start", ORBIS_PAD_BUTTON_OPTIONS },
    [SDL_CONTROLLER_BUTTON_LEFTSTICK] = { "leftstick", ORBIS_PAD_BUTTON_L3 },
    [SDL_CONTROLLER_BUTTON_RIGHTSTICK] = { "rightstick", ORBIS_PAD_BUTTON_R3 },
    [SDL_CONTROLLER_BUTTON_LEFTSHOULDER] = { "leftshoulder", ORBIS_PAD_BUTTON_L1 },
    [SDL_CONTROLLER_BUTTON_RIGHTSHOULDER] = { "rightshoulder", ORBIS_PAD_BUTTON_R1 },
    [SDL_CONTROLLER_BUTTON_DPAD_UP] = { "dpup", ORBIS_PAD_BUTTON_UP },
    [SDL_CONTROLLER_BUTTON_DPAD_DOWN] = { "dpdown", ORBIS_PAD_BUTTON_DOWN },
    [SDL_CONTROLLER_BUTTON_DPAD_LEFT] = { "dpleft", ORBIS_PAD_BUTTON_LEFT },
    [SDL_CONTROLLER_BUTTON_DPAD_RIGHT] = { "dpright", ORBIS_PAD_BUTTON_RIGHT },
};

Uint8 SDL_GameControllerGetButton(SDL_GameController *c, SDL_GameControllerButton b)
{
    return b >= 0 && b < SDL_CONTROLLER_BUTTON_MAX && (pad_state.buttons & buttons[b].bit) != 0;
}

SDL_GameControllerButton SDL_GameControllerGetButtonFromString(const char *s)
{
    int i;

    for (i = 0; i < SDL_CONTROLLER_BUTTON_MAX; i++)
        if (buttons[i].name && !strcmp(buttons[i].name, s))
            return i;
    return SDL_CONTROLLER_BUTTON_INVALID;
}

Sint16 SDL_GameControllerGetAxis(SDL_GameController *c, SDL_GameControllerAxis a)
{
    int v;

    if (a == SDL_CONTROLLER_AXIS_TRIGGERLEFT || a == SDL_CONTROLLER_AXIS_TRIGGERRIGHT) {
        v = a == SDL_CONTROLLER_AXIS_TRIGGERLEFT ? pad_state.analogButtons.l2 : pad_state.analogButtons.r2;
        return (Sint16)(v * 128);
    }
    v = a == SDL_CONTROLLER_AXIS_LEFTX ? pad_state.leftStick.x : a == SDL_CONTROLLER_AXIS_LEFTY ? pad_state.leftStick.y
        : a == SDL_CONTROLLER_AXIS_RIGHTX ? pad_state.rightStick.x : pad_state.rightStick.y;
    return (Sint16)(v * 257 - 32768);
}

const Uint8 *SDL_GetKeyboardState(int *n)
{
    static Uint8 none[SDL_NUM_SCANCODES];

    if (n)
        *n = SDL_NUM_SCANCODES;
    return none;
}

SDL_Scancode SDL_GetScancodeFromName(const char *s) { (void)s; return SDL_SCANCODE_UNKNOWN; }

/* ---- sound ---- */

#define GRAIN 256                       /* frames per output call */
#define RING (1u << 17)                 /* bytes */
static uint8_t ring[RING];
static uint32_t ring_r, ring_w;
static pthread_mutex_t ring_lock = PTHREAD_MUTEX_INITIALIZER;
static int audio_h;

static void *audio_thread(void *arg)
{
    static int16_t out[GRAIN * 2];

    ps4_thread_role(THREAD_SOUND, 0);

    for (;;) {
        uint32_t have, i;

        rt_park();

        pthread_mutex_lock(&ring_lock);
        have = ring_w - ring_r;
        if (have > sizeof(out))
            have = sizeof(out);
        for (i = 0; i < have; i++)
            ((uint8_t *)out)[i] = ring[(ring_r + i) % RING];
        ring_r += have;
        pthread_mutex_unlock(&ring_lock);
        memset((uint8_t *)out + have, 0, sizeof(out) - have);
        if (sceAudioOutOutput(audio_h, out) < 0)        /* waits for the previous grain */
            sceKernelUsleep(5000);              /* (an error does not wait: never spin) */
    }
    return NULL;
}

SDL_AudioDeviceID SDL_OpenAudioDevice(const char *dev, int capture, const SDL_AudioSpec *want, SDL_AudioSpec *have, int ch)
{
    pthread_t t;

    if (want->format != AUDIO_S16SYS || want->channels != 2 || want->freq != 48000)
        return 0;
    sceAudioOutInit();
    audio_h = sceAudioOutOpen(ORBIS_USER_SERVICE_USER_ID_SYSTEM, ORBIS_AUDIO_OUT_PORT_TYPE_MAIN, 0, GRAIN, 48000,
                              ORBIS_AUDIO_OUT_PARAM_FORMAT_S16_STEREO);
    if (audio_h <= 0 || pthread_create(&t, NULL, audio_thread, NULL) != 0)
        return 0;
    if (have)
        *have = *want;
    return 2;
}

void SDL_PauseAudioDevice(SDL_AudioDeviceID d, int on) { (void)d; (void)on; }
const char *SDL_GetCurrentAudioDriver(void) { return "PS4"; }

Uint32 SDL_GetQueuedAudioSize(SDL_AudioDeviceID d)
{
    Uint32 n;

    pthread_mutex_lock(&ring_lock);
    n = ring_w - ring_r;
    pthread_mutex_unlock(&ring_lock);
    return n;
}

int SDL_QueueAudio(SDL_AudioDeviceID d, const void *p, Uint32 n)
{
    uint32_t i;

    pthread_mutex_lock(&ring_lock);
    for (i = 0; i < n && ring_w - ring_r < RING; i++)
        ring[ring_w++ % RING] = ((const uint8_t *)p)[i];
    pthread_mutex_unlock(&ring_lock);
    return 0;
}
