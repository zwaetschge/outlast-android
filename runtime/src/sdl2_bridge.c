/*
 * sdl2_bridge.c - Direct SDL2 2.32 bridge for Outlast's 78 SDL_* imports.
 *
 * Works natively on both Linux host (Xvfb/Mesa) and Android ARM64 (SDLActivity).
 * Bridges SDL_OpenAudioDevice callbacks into guest code via ol_call and routes
 * SDL_GL_GetProcAddress through ol_gl_get_proc().
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "ol.h"
#include <SDL.h>
#include <dlfcn.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

int ol_gles_mode = 0;

static void mkdir_p(const char *path)
{
    char tmp[1200];
    snprintf(tmp, sizeof tmp, "%s", path);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') { *p = 0; mkdir(tmp, 0777); *p = '/'; }
    }
    mkdir(tmp, 0777);
}

/* ---- Core / Paths / System ---- */
static void imp_SDL_Init(SeCpu *c)
{
    uint32_t fl = AU(0);
    /* Drop haptic if unsupported on headless host */
    uint32_t eff = fl & ~SDL_INIT_HAPTIC;
    int r = SDL_Init(eff);
    if (r != 0) ol_log("[sdl] SDL_Init(%#x) failed: %s", eff, SDL_GetError());
    else ol_log("[sdl] SDL_Init(%#x) -> ok", eff);
    RET(r);
}
static void imp_SDL_WasInit(SeCpu *c) { RET(SDL_WasInit(AU(0))); }
static void imp_SDL_Quit(SeCpu *c)    { SDL_Quit(); RETV(); }
static void imp_SDL_GetError(SeCpu *c){ RET((uint64_t)(uintptr_t)SDL_GetError()); }
static void imp_SDL_free(SeCpu *c)    { SDL_free(AP(0)); RETV(); }
static void imp_SDL_memset(SeCpu *c)  { RET((uint64_t)(uintptr_t)memset(AP(0), AI(1), (size_t)A(2))); }
static void imp_SDL_GetCPUCount(SeCpu *c)  { RET(SDL_GetCPUCount()); }
static void imp_SDL_GetSystemRAM(SeCpu *c) { RET(SDL_GetSystemRAM()); }
static void imp_SDL_GetPerformanceCounter(SeCpu *c)   { RET(SDL_GetPerformanceCounter()); }
static void imp_SDL_GetPerformanceFrequency(SeCpu *c) { RET(SDL_GetPerformanceFrequency()); }

static void imp_SDL_GetBasePath(SeCpu *c)
{
    char buf[1200];
    snprintf(buf, sizeof buf, "%s/Binaries/Linux/", ol_gamedir[0] ? ol_gamedir : ".");
    char *s = SDL_strdup(buf);
    ol_log("[sdl] SDL_GetBasePath -> %s", s);
    RET((uint64_t)(uintptr_t)s);
}

static void imp_SDL_GetPrefPath(SeCpu *c)
{
    const char *org = AS(0), *app = AS(1);
    char buf[1200];
    snprintf(buf, sizeof buf, "%s/pref/%s/%s/",
             ol_userdir[0] ? ol_userdir : ".",
             org ? org : "RedBarrels", app ? app : "Outlast");
    mkdir_p(buf);
    char *s = SDL_strdup(buf);
    ol_log("[sdl] SDL_GetPrefPath(%s, %s) -> %s", org ? org : "", app ? app : "", s);
    RET((uint64_t)(uintptr_t)s);
}

/* ---- Displays & Windowing ---- */
static const int g_ol_std_modes[][2] = {
    /* 4:3 */   {640,480},{720,540},{800,600},{960,720},{1024,768},{1200,900},{1280,960},{1440,1080},{1600,1200},
    /* 16:10 */ {864,540},{1152,720},{1280,800},{1440,900},{1680,1050},{1920,1200},
    /* 3:2 */   {810,540},{1080,720},{1350,900},{1620,1080},
    /* 16:9 */  {960,540},{1280,720},{1600,900},{1920,1080},
};
static int ol_build_modes(int out[][2], int max_n)
{
    int n = 0;
    const char *rw = getenv("OL_WIDTH"), *rh = getenv("OL_HEIGHT");
    int ew = rw ? atoi(rw) : 0, eh = rh ? atoi(rh) : 0;
    if (ew >= 320 && eh >= 200 && n < max_n) { out[n][0] = ew; out[n][1] = eh; n++; }
    for (size_t i = 0; i < sizeof(g_ol_std_modes) / sizeof(g_ol_std_modes[0]) && n < max_n; i++) {
        int w = g_ol_std_modes[i][0], h = g_ol_std_modes[i][1], dup = 0;
        for (int k = 0; k < n; k++) if (out[k][0] == w && out[k][1] == h) { dup = 1; break; }
        if (!dup) { out[n][0] = w; out[n][1] = h; n++; }
    }
    return n;
}
static void imp_SDL_GetNumVideoDisplays(SeCpu *c) { RET(SDL_GetNumVideoDisplays()); }
static void imp_SDL_GetNumDisplayModes(SeCpu *c)
{
#ifdef __ANDROID__
    int modes[32][2];
    RET(ol_build_modes(modes, 32));
#else
    RET(SDL_GetNumDisplayModes(AI(0)));
#endif
}

static void clamp_mode_to_env(SDL_DisplayMode *m)
{
    if (!m) return;
    const char *rw = getenv("OL_WIDTH"), *rh = getenv("OL_HEIGHT");
    if (rw && atoi(rw) > 0) m->w = atoi(rw);
    if (rh && atoi(rh) > 0) m->h = atoi(rh);
}

static void imp_SDL_GetDisplayMode(SeCpu *c)
{
    SDL_DisplayMode *m = (SDL_DisplayMode *)AP(2);
#ifdef __ANDROID__
    int modes[32][2];
    int n = ol_build_modes(modes, 32), idx = AI(1);
    if (!m || idx < 0 || idx >= n) { RET(-1); return; }
    if (SDL_GetCurrentDisplayMode(AI(0), m) != 0) {
        memset(m, 0, sizeof(*m));
        m->format = SDL_PIXELFORMAT_RGBA8888;
        m->refresh_rate = 60;
    }
    m->w = modes[idx][0];
    m->h = modes[idx][1];
    RET(0);
#else
    int r = SDL_GetDisplayMode(AI(0), AI(1), m);
    RET(r);
#endif
}
static void imp_SDL_GetCurrentDisplayMode(SeCpu *c)
{
    SDL_DisplayMode *m = (SDL_DisplayMode *)AP(1);
    int r = SDL_GetCurrentDisplayMode(AI(0), m);
#ifdef __ANDROID__
    if (r == 0) clamp_mode_to_env(m);
#endif
    RET(r);
}
static void imp_SDL_GetClosestDisplayMode(SeCpu *c)
{
    SDL_DisplayMode *res = SDL_GetClosestDisplayMode(AI(0), (const SDL_DisplayMode *)AP(1), (SDL_DisplayMode *)AP(2));
#ifdef __ANDROID__
    if (res) clamp_mode_to_env(res);
#endif
    RET((uint64_t)(uintptr_t)res);
}
static void imp_SDL_GetDisplayBounds(SeCpu *c)
{
    SDL_Rect *rc = (SDL_Rect *)AP(1);
    int r = SDL_GetDisplayBounds(AI(0), rc);
#ifdef __ANDROID__
    if (r == 0 && rc) {
        const char *rw = getenv("OL_WIDTH"), *rh = getenv("OL_HEIGHT");
        if (rw && atoi(rw) > 0) rc->w = atoi(rw);
        if (rh && atoi(rh) > 0) rc->h = atoi(rh);
    }
#endif
    RET(r);
}

#ifdef __ANDROID__
static SDL_Window *g_android_win = NULL;
#endif

static void imp_SDL_CreateWindow(SeCpu *c)
{
    const char *title = AS(0);
    int x = AI(1), y = AI(2), w = AI(3), h = AI(4);
    uint32_t flags = AU(5);
    const char *rw = getenv("OL_WIDTH"), *rh = getenv("OL_HEIGHT");
    if (rw && atoi(rw) > 0) w = atoi(rw);
    if (rh && atoi(rh) > 0) h = atoi(rh);
#ifdef __ANDROID__
    (void)x; (void)y;
    ol_gles_mode = 1;
    if (g_android_win) {
        ol_log("[sdl] CreateWindow '%s' %dx%d flags=%#x -> reuse android win %p",
               title ? title : "", w, h, flags, (void *)g_android_win);
        RET((uint64_t)(uintptr_t)g_android_win);
    }
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 2);
    flags = SDL_WINDOW_FULLSCREEN_DESKTOP | SDL_WINDOW_OPENGL | SDL_WINDOW_SHOWN;
    g_android_win = SDL_CreateWindow(title ? title : "Outlast",
                                     SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED, w, h, flags);
    ol_log("[sdl] CreateWindow '%s' %dx%d flags=%#x -> %p (%s)",
           title ? title : "", w, h, flags, (void *)g_android_win,
           g_android_win ? "ok" : SDL_GetError());
    RET((uint64_t)(uintptr_t)g_android_win);
#else
    if (ol_gles_mode) flags &= ~(SDL_WINDOW_FULLSCREEN | SDL_WINDOW_FULLSCREEN_DESKTOP);
    SDL_Window *win = SDL_CreateWindow(title ? title : "Outlast", x, y, w, h, flags);
    ol_log("[sdl] CreateWindow '%s' %dx%d flags=%#x -> %p (%s)",
           title ? title : "", w, h, flags, (void *)win, win ? "ok" : SDL_GetError());
    RET((uint64_t)(uintptr_t)win);
#endif
}
static void imp_SDL_DestroyWindow(SeCpu *c)
{
    SDL_Window *w = (SDL_Window *)AP(0);
#ifdef __ANDROID__
    if (w == g_android_win) {
        ol_log("[sdl] DestroyWindow(%p) ignored on Android (persistent surface)", (void *)w);
        RETV();
    }
#endif
    SDL_DestroyWindow(w);
    RETV();
}
static void imp_SDL_ShowWindow(SeCpu *c)          { SDL_ShowWindow((SDL_Window *)AP(0)); RETV(); }
static void imp_SDL_SetWindowSize(SeCpu *c)       { SDL_SetWindowSize((SDL_Window *)AP(0), AI(1), AI(2)); RETV(); }
static void imp_SDL_SetWindowPosition(SeCpu *c)   { SDL_SetWindowPosition((SDL_Window *)AP(0), AI(1), AI(2)); RETV(); }
static void imp_SDL_SetWindowIcon(SeCpu *c)       { if (AP(0) && AP(1)) SDL_SetWindowIcon((SDL_Window *)AP(0), (SDL_Surface *)AP(1)); RETV(); }
static void imp_SDL_GetWindowDisplayIndex(SeCpu *c){ RET(SDL_GetWindowDisplayIndex((SDL_Window *)AP(0))); }
static void imp_SDL_GetWindowTitle(SeCpu *c)      { RET((uint64_t)(uintptr_t)SDL_GetWindowTitle((SDL_Window *)AP(0))); }
static void imp_SDL_ShowMessageBox(SeCpu *c)
{
    const SDL_MessageBoxData *d = (const SDL_MessageBoxData *)AP(0);
    ol_log("[sdl] ShowMessageBox: %s — %s",
           (d && d->title) ? d->title : "", (d && d->message) ? d->message : "");
    if (AP(1)) *(int *)AP(1) = 0;
    RET(0);
}

/* ---- OpenGL Context ---- */
static void *g_egl_dpy = NULL;
static int g_share_next_ctx = 0;
static SDL_GLContext g_shared_ctx = NULL;
static SDL_GLContext g_render_ctx = NULL;

static void imp_SDL_GL_SetAttribute(SeCpu *c)
{
    SDL_GLattr attr = (SDL_GLattr)AI(0);
    int val = AI(1);
    int eff = val;
#ifdef __ANDROID__
    ol_gles_mode = 1;
#else
    if (getenv("OL_GLES") && atoi(getenv("OL_GLES")) != 0) ol_gles_mode = 1;
#endif
    if (ol_gles_mode) {
        if (attr == SDL_GL_CONTEXT_PROFILE_MASK) eff = SDL_GL_CONTEXT_PROFILE_ES;
        else if (attr == SDL_GL_CONTEXT_MAJOR_VERSION) eff = 3;
        else if (attr == SDL_GL_CONTEXT_MINOR_VERSION) eff = 2;
        else if (attr == SDL_GL_SHARE_WITH_CURRENT_CONTEXT && val != 0) g_share_next_ctx = 1;
    }
    int r = SDL_GL_SetAttribute(attr, eff);
    ol_log("[sdl] GL_SetAttribute(%d, %d -> %d) = %d", (int)attr, val, eff, r);
    RET(r);
}

/* EGL surfaceless handling: EGL forbids binding the same window EGLSurface to two threads
 * simultaneously. UE3 creates ctx1 (SharedContext, held by main/loader thread) and then sets
 * SHARE_WITH_CURRENT_CONTEXT=1 to create ctx2 (RenderingContext, used by render thread for
 * FBO 0 + SDL_GL_SwapWindow). Keep SharedContext surfaceless once RenderingContext exists so
 * the real window EGLSurface is always free for the RenderingContext. */

static void capture_egl_display(void)
{
    if (g_egl_dpy || !ol_gles_mode) return;
    typedef void *(*PFN_ecd)(void);
    PFN_ecd ecd = (PFN_ecd)dlsym(RTLD_DEFAULT, "eglGetCurrentDisplay");
    if (!ecd) {
        void *h = dlopen("libEGL.so", RTLD_LAZY | RTLD_NOLOAD);
        if (!h) h = dlopen("libEGL.so.1", RTLD_LAZY | RTLD_NOLOAD);
        if (h) ecd = (PFN_ecd)dlsym(h, "eglGetCurrentDisplay");
    }
    if (ecd) {
        void *d = ecd();
        if (d) g_egl_dpy = d;
    }
}

static int egl_make_current_surfaceless(SDL_GLContext ctx)
{
    capture_egl_display();
    if (!g_egl_dpy) return -1;
    typedef unsigned int (*PFN_emc)(void *, void *, void *, void *);
    static PFN_emc emc = NULL;
    if (!emc) {
        emc = (PFN_emc)dlsym(RTLD_DEFAULT, "eglMakeCurrent");
        if (!emc) {
            void *h = dlopen("libEGL.so", RTLD_LAZY | RTLD_NOLOAD);
            if (!h) h = dlopen("libEGL.so.1", RTLD_LAZY | RTLD_NOLOAD);
            if (h) emc = (PFN_emc)dlsym(h, "eglMakeCurrent");
        }
    }
    if (!emc) return -1;
    /* Clear SDL2's TLS current context first so SDL_GL_MakeCurrent(win, render_ctx)
     * will never falsely short-circuit as a no-op on a later switch! */
    if (SDL_GL_GetCurrentContext() != NULL) {
        SDL_GL_MakeCurrent(NULL, NULL);
    }
    unsigned int ok = emc(g_egl_dpy, NULL /* EGL_NO_SURFACE */, NULL /* EGL_NO_SURFACE */, (void *)ctx);
    return ok ? 0 : -1;
}

static void *egl_get_current_context(void)
{
    typedef void *(*PFN_egcc)(void);
    static PFN_egcc egcc = NULL;
    if (!egcc) {
        egcc = (PFN_egcc)dlsym(RTLD_DEFAULT, "eglGetCurrentContext");
        if (!egcc) {
            void *h = dlopen("libEGL.so", RTLD_LAZY | RTLD_NOLOAD);
            if (!h) h = dlopen("libEGL.so.1", RTLD_LAZY | RTLD_NOLOAD);
            if (h) egcc = (PFN_egcc)dlsym(h, "eglGetCurrentContext");
        }
    }
    return egcc ? egcc() : NULL;
}

static void imp_SDL_GL_CreateContext(SeCpu *c)
{
    SDL_Window *win = (SDL_Window *)AP(0);
    SDL_GLContext prev = SDL_GL_GetCurrentContext();
    SDL_GLContext ctx = SDL_GL_CreateContext(win);
    ol_log("[sdl] GL_CreateContext(%p) -> %p (%s)", (void *)win, (void *)ctx, ctx ? "ok" : SDL_GetError());
    if (ctx) {
        capture_egl_display();
        if (ol_gles_mode && g_share_next_ctx && prev && prev != ctx) {
            g_shared_ctx = prev;
            g_render_ctx = ctx;
            g_share_next_ctx = 0;
            ol_log("[sdl] EGL pair: shared=%p render=%p", (void *)g_shared_ctx, (void *)g_render_ctx);
        }
        typedef const unsigned char *(*PFN_gs)(unsigned int);
        PFN_gs gs = (PFN_gs)SDL_GL_GetProcAddress("glGetString");
        if (gs) {
            ol_log("[gl] %s | %s | %s | GLSL %s",
                   gs(0x1F00) ? (const char *)gs(0x1F00) : "?",
                   gs(0x1F01) ? (const char *)gs(0x1F01) : "?",
                   gs(0x1F02) ? (const char *)gs(0x1F02) : "?",
                   gs(0x8B8C) ? (const char *)gs(0x8B8C) : "?");
        }
    }
    RET((uint64_t)(uintptr_t)ctx);
}

static void imp_SDL_GL_DeleteContext(SeCpu *c)
{
    SDL_GLContext ctx = (SDL_GLContext)AP(0);
    if (ctx == g_shared_ctx) g_shared_ctx = NULL;
    if (ctx == g_render_ctx) g_render_ctx = NULL;
    SDL_GL_DeleteContext(ctx);
    RETV();
}

static void imp_SDL_GL_MakeCurrent(SeCpu *c)
{
    static int n_mc = 0;
    SDL_Window *w = (SDL_Window *)AP(0);
    SDL_GLContext ctx = (SDL_GLContext)AP(1);
    if (ol_gles_mode && !ctx) {
        /* Ensure both SDL2 TLS and any surfaceless EGL context are cleanly unbound. */
        int r = SDL_GL_MakeCurrent(w, NULL);
        if (egl_get_current_context() != NULL) egl_make_current_surfaceless(NULL);
        if (++n_mc <= 64 || r != 0) {
            ol_log("[sdl] GL_MakeCurrent(tid=%ld %p, 0x0) = %d (%s)", (long)gettid(), (void *)w, r, r ? SDL_GetError() : "ok");
        }
        RET(r);
    }
    if (ol_gles_mode && ctx && g_render_ctx && ctx == g_shared_ctx) {
        /* Always bind the background SharedContext surfaceless so the real window
         * EGLSurface stays free for the RenderingContext on the render thread. */
        if (egl_make_current_surfaceless(ctx) == 0) {
            if (++n_mc <= 64) ol_log("[sdl] GL_MakeCurrent(tid=%ld %p, shared=%p) -> surfaceless ok", (long)gettid(), (void *)w, (void *)ctx);
            RET(0);
        }
    }
    int r = SDL_GL_MakeCurrent(w, ctx);
    if (r != 0 && ol_gles_mode && ctx) {
        if (egl_make_current_surfaceless(ctx) == 0) {
            ol_log("[sdl] GL_MakeCurrent(tid=%ld %p, %p) -> fallback surfaceless ok", (long)gettid(), (void *)w, (void *)ctx);
            RET(0);
        }
    }
    if (++n_mc <= 64 || r != 0) {
        ol_log("[sdl] GL_MakeCurrent(tid=%ld %p, %p) = %d (%s)", (long)gettid(), (void *)w, (void *)ctx, r, r ? SDL_GetError() : "ok");
    }
    RET(r);
}
static void imp_SDL_GL_GetCurrentContext(SeCpu *c)
{
    if (ol_gles_mode && g_egl_dpy) {
        RET((uint64_t)(uintptr_t)egl_get_current_context());
    }
    RET((uint64_t)(uintptr_t)SDL_GL_GetCurrentContext());
}
static void imp_SDL_GL_GetCurrentWindow(SeCpu *c) { RET((uint64_t)(uintptr_t)SDL_GL_GetCurrentWindow()); }
static void imp_SDL_GL_GetDrawableSize(SeCpu *c)  { SDL_GL_GetDrawableSize((SDL_Window *)AP(0), (int *)AP(1), (int *)AP(2)); RETV(); }
static void imp_SDL_GL_SetSwapInterval(SeCpu *c)  { RET(SDL_GL_SetSwapInterval(AI(0))); }
static void imp_SDL_GL_GetSwapInterval(SeCpu *c)  { RET(SDL_GL_GetSwapInterval()); }
static void imp_SDL_GL_GetProcAddress(SeCpu *c)   { RET(ol_gl_get_proc(AS(0))); }

static void dump_ppm_shot(SDL_Window *win, const char *path)
{
    typedef void (*PFN_rp)(int, int, int, int, unsigned int, unsigned int, void *);
    PFN_rp rp = (PFN_rp)SDL_GL_GetProcAddress("glReadPixels");
    if (!rp) return;
    int w = 0, h = 0;
    SDL_GL_GetDrawableSize(win, &w, &h);
    if (w <= 0 || h <= 0) return;
    uint8_t *rgba = malloc((size_t)w * (size_t)h * 4);
    if (!rgba) return;
    rp(0, 0, w, h, 0x1908 /* GL_RGBA */, 0x1401 /* GL_UNSIGNED_BYTE */, rgba);
    FILE *f = fopen(path, "wb");
    if (f) {
        fprintf(f, "P6\n%d %d\n255\n", w, h);
        for (int y = h - 1; y >= 0; y--) {
            const uint8_t *row = rgba + (size_t)y * (size_t)w * 4;
            for (int x = 0; x < w; x++) {
                fputc(row[x * 4 + 0], f);
                fputc(row[x * 4 + 1], f);
                fputc(row[x * 4 + 2], f);
            }
        }
        fclose(f);
        ol_log("[shot] saved %dx%d frame to %s", w, h, path);
    }
    free(rgba);
}

volatile uint64_t ol_swap_frames = 0;

static void imp_SDL_GL_SwapWindow(SeCpu *c)
{
    static uint64_t frames = 0, last_frames = 0;
    static double last_t = 0.0;
    SDL_Window *win = (SDL_Window *)AP(0);
    frames++;
    ol_swap_frames = frames;
    if (frames <= 10) {
        int dw = 0, dh = 0;
        SDL_GL_GetDrawableSize(win, &dw, &dh);
        ol_log("[swap] frame %llu (%dx%d)", (unsigned long long)frames, dw, dh);
    }
    const char *shot_path = getenv("OL_SHOT_PATH");
    const char *shot_frame = getenv("OL_SHOT_FRAME");
    if (shot_path && shot_frame && frames == (uint64_t)atoll(shot_frame)) {
        dump_ppm_shot(win, shot_path);
        if (getenv("OL_SHOT_EXIT") && atoi(getenv("OL_SHOT_EXIT")) != 0) {
            ol_log("[shot] OL_SHOT_EXIT set, exiting cleanly");
            _exit(0);
        }
    }
    SDL_GL_SwapWindow(win);
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    double now = (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
    if (last_t == 0.0) last_t = now;
    else if (now - last_t >= 5.0) {
        double fps = (double)(frames - last_frames) / (now - last_t);
        uint64_t comp = 0, cached = 0;
        w64_jit_stats(&comp, &cached);
        ol_log("[fps] %.1f (frame %llu, jit compiled=%llu cached=%llu)",
               fps, (unsigned long long)frames, (unsigned long long)comp, (unsigned long long)cached);
        last_t = now;
        last_frames = frames;
    }
    RETV();
}

/* ---- 2D Renderer / Surface / RWops ---- */
static void imp_SDL_CreateRenderer(SeCpu *c)
{
    /* Splash screen uses SDL_CreateRenderer after IMG_Load (which returns NULL); skip in GLES mode
     * so SDL2's 2D renderer never interferes with the EGL/GLES 3.2 context or Android's single surface. */
    if (ol_gles_mode) RET(0);
    RET((uint64_t)(uintptr_t)SDL_CreateRenderer((SDL_Window *)AP(0), AI(1), AU(2)));
}
static void imp_SDL_DestroyRenderer(SeCpu *c)         { SDL_DestroyRenderer((SDL_Renderer *)AP(0)); RETV(); }
static void imp_SDL_CreateTextureFromSurface(SeCpu *c){ RET((uint64_t)(uintptr_t)SDL_CreateTextureFromSurface((SDL_Renderer *)AP(0), (SDL_Surface *)AP(1))); }
static void imp_SDL_DestroyTexture(SeCpu *c)          { SDL_DestroyTexture((SDL_Texture *)AP(0)); RETV(); }
static void imp_SDL_RenderClear(SeCpu *c)             { RET(SDL_RenderClear((SDL_Renderer *)AP(0))); }
static void imp_SDL_RenderCopy(SeCpu *c)              { RET(SDL_RenderCopy((SDL_Renderer *)AP(0), (SDL_Texture *)AP(1), (const SDL_Rect *)AP(2), (const SDL_Rect *)AP(3))); }
static void imp_SDL_RenderPresent(SeCpu *c)           { SDL_RenderPresent((SDL_Renderer *)AP(0)); RETV(); }
static void imp_SDL_FreeSurface(SeCpu *c)             { SDL_FreeSurface((SDL_Surface *)AP(0)); RETV(); }
static void imp_SDL_RWFromFile(SeCpu *c)              { RET((uint64_t)(uintptr_t)SDL_RWFromFile(AS(0), AS(1))); }
static void imp_SDL_LoadBMP_RW(SeCpu *c)              { RET((uint64_t)(uintptr_t)SDL_LoadBMP_RW((SDL_RWops *)AP(0), AI(1))); }

/* ---- Events, Mouse, Clipboard, GameController, Haptic ---- */
static void imp_SDL_PumpEvents(SeCpu *c)              { SDL_PumpEvents(); RETV(); }
static void imp_SDL_PeepEvents(SeCpu *c)              { RET(SDL_PeepEvents((SDL_Event *)AP(0), AI(1), (SDL_eventaction)AI(2), AU(3), AU(4))); }
static void imp_SDL_EventState(SeCpu *c)              { RET(SDL_EventState(AU(0), AI(1))); }
static void imp_SDL_ShowCursor(SeCpu *c)              { RET(SDL_ShowCursor(AI(0))); }
static void imp_SDL_SetRelativeMouseMode(SeCpu *c)    { RET(SDL_SetRelativeMouseMode((SDL_bool)AI(0))); }
volatile int32_t ol_touch_dx = 0;
volatile int32_t ol_touch_dy = 0;

static void imp_SDL_GetRelativeMouseState(SeCpu *c)
{
    int *px = (int *)AP(0), *py = (int *)AP(1);
    int x = 0, y = 0;
    Uint32 m = SDL_GetRelativeMouseState(&x, &y);
    x += __atomic_exchange_n(&ol_touch_dx, 0, __ATOMIC_ACQ_REL);
    y += __atomic_exchange_n(&ol_touch_dy, 0, __ATOMIC_ACQ_REL);
    if (px) *px = x;
    if (py) *py = y;
    RET(m);
}
static void imp_SDL_GetClipboardText(SeCpu *c)        { RET((uint64_t)(uintptr_t)SDL_GetClipboardText()); }
static void imp_SDL_SetClipboardText(SeCpu *c)        { RET(SDL_SetClipboardText(AS(0))); }

static void imp_SDL_NumJoysticks(SeCpu *c)            { RET(SDL_NumJoysticks()); }
static void imp_SDL_IsGameController(SeCpu *c)        { RET(SDL_IsGameController(AI(0))); }
static void imp_SDL_GameControllerOpen(SeCpu *c)      { RET((uint64_t)(uintptr_t)SDL_GameControllerOpen(AI(0))); }
static void imp_SDL_GameControllerClose(SeCpu *c)     { SDL_GameControllerClose((SDL_GameController *)AP(0)); RETV(); }
static void imp_SDL_GameControllerEventState(SeCpu *c){ RET(SDL_GameControllerEventState(AI(0))); }
static void imp_SDL_GameControllerGetAttached(SeCpu *c){ RET(SDL_GameControllerGetAttached((SDL_GameController *)AP(0))); }
static void imp_SDL_GameControllerGetAxis(SeCpu *c)
{
    SDL_GameControllerAxis axis = (SDL_GameControllerAxis)AI(1);
    int32_t v = (int32_t)SDL_GameControllerGetAxis((SDL_GameController *)AP(0), axis);
    /* Outlast's Linux FSDLViewport multiplies RIGHTY by -1/32768 AND DefaultInput.ini binds
     * LookYCommand with Speed=-12.0 (opposite sign to negated MouseY), inverting vertical look.
     * Negate RIGHTY here so pushing the right stick UP looks UP and DOWN looks DOWN. */
    if (axis == SDL_CONTROLLER_AXIS_RIGHTY) {
        v = (v == -32768) ? 32767 : -v;
    }
    RET((int64_t)v);
}
static void imp_SDL_GameControllerGetButton(SeCpu *c) { RET(SDL_GameControllerGetButton((SDL_GameController *)AP(0), (SDL_GameControllerButton)AI(1))); }
static void imp_SDL_GameControllerGetJoystick(SeCpu *c){ RET((uint64_t)(uintptr_t)SDL_GameControllerGetJoystick((SDL_GameController *)AP(0))); }

static void imp_SDL_HapticOpenFromJoystick(SeCpu *c)  { RET(0); }
static void imp_SDL_HapticClose(SeCpu *c)             { RETV(); }
static void imp_SDL_HapticQuery(SeCpu *c)             { RET(0); }
static void imp_SDL_HapticRumbleSupported(SeCpu *c)   { RET(0); }
static void imp_SDL_HapticRumbleInit(SeCpu *c)        { RET(-1); }
static void imp_SDL_HapticRumblePlay(SeCpu *c)        { RET(0); }
static void imp_SDL_HapticNewEffect(SeCpu *c)         { RET(-1); }
static void imp_SDL_HapticRunEffect(SeCpu *c)         { RET(0); }
static void imp_SDL_HapticDestroyEffect(SeCpu *c)     { RETV(); }
static void imp_SDL_HapticStopAll(SeCpu *c)           { RET(0); }

/* ---- Audio (wraps guest callback cleanly via ol_call) ---- */
typedef struct {
    uint64_t guest_cb;
    uint64_t guest_ud;
    uint64_t cb_count;
} audio_tramp_t;

static audio_tramp_t g_audio_tramp[8];
static int g_naudio_tramp;

static void sdl_audio_trampoline(void *userdata, Uint8 *stream, int len)
{
    audio_tramp_t *at = (audio_tramp_t *)userdata;
    if (!at || !at->guest_cb) { memset(stream, 0, (size_t)len); return; }
    if (++at->cb_count == 1) {
        ol_log("[audio] callback #1 cb=%#llx len=%d", (unsigned long long)at->guest_cb, len);
    }
    ol_call(ol_thread_cpu(), at->guest_cb, 3, at->guest_ud, (uint64_t)(uintptr_t)stream, (uint64_t)(uint32_t)len);
}

static void imp_SDL_OpenAudioDevice(SeCpu *c)
{
    const char *dev = AS(0);
    int iscapture = AI(1);
    const SDL_AudioSpec *desired = (const SDL_AudioSpec *)AP(2);
    SDL_AudioSpec *obtained = (SDL_AudioSpec *)AP(3);
    int allowed = AI(4);
    SDL_AudioSpec hd;
    memset(&hd, 0, sizeof hd);
    if (desired) {
        hd = *desired;
        if (desired->callback) {
            int slot = g_naudio_tramp < 8 ? g_naudio_tramp++ : 7;
            g_audio_tramp[slot].guest_cb = (uint64_t)(uintptr_t)desired->callback;
            g_audio_tramp[slot].guest_ud = (uint64_t)(uintptr_t)desired->userdata;
            g_audio_tramp[slot].cb_count = 0;
            hd.callback = sdl_audio_trampoline;
            hd.userdata = &g_audio_tramp[slot];
        }
    }
    SDL_AudioDeviceID id = SDL_OpenAudioDevice(dev, iscapture, desired ? &hd : NULL, obtained, allowed);
    ol_log("[sdl] OpenAudioDevice(%s, freq=%d ch=%d fmt=%#x cb=%p) -> %u",
           dev ? dev : "default", desired ? desired->freq : 0, desired ? desired->channels : 0,
           desired ? desired->format : 0, desired ? (void *)desired->callback : NULL, (unsigned)id);
    RET(id);
}
static void imp_SDL_PauseAudioDevice(SeCpu *c) { SDL_PauseAudioDevice((SDL_AudioDeviceID)AU(0), AI(1)); RETV(); }
static void imp_SDL_CloseAudioDevice(SeCpu *c) { SDL_CloseAudioDevice((SDL_AudioDeviceID)AU(0)); RETV(); }

static const ol_export_t g_sdl2_exports[] = {
    {"SDL_Init", imp_SDL_Init}, {"SDL_WasInit", imp_SDL_WasInit}, {"SDL_Quit", imp_SDL_Quit},
    {"SDL_GetError", imp_SDL_GetError}, {"SDL_free", imp_SDL_free}, {"SDL_memset", imp_SDL_memset},
    {"SDL_GetCPUCount", imp_SDL_GetCPUCount}, {"SDL_GetSystemRAM", imp_SDL_GetSystemRAM},
    {"SDL_GetPerformanceCounter", imp_SDL_GetPerformanceCounter},
    {"SDL_GetPerformanceFrequency", imp_SDL_GetPerformanceFrequency},
    {"SDL_GetBasePath", imp_SDL_GetBasePath}, {"SDL_GetPrefPath", imp_SDL_GetPrefPath},
    {"SDL_GetNumVideoDisplays", imp_SDL_GetNumVideoDisplays},
    {"SDL_GetNumDisplayModes", imp_SDL_GetNumDisplayModes},
    {"SDL_GetDisplayMode", imp_SDL_GetDisplayMode},
    {"SDL_GetCurrentDisplayMode", imp_SDL_GetCurrentDisplayMode},
    {"SDL_GetClosestDisplayMode", imp_SDL_GetClosestDisplayMode},
    {"SDL_GetDisplayBounds", imp_SDL_GetDisplayBounds},
    {"SDL_CreateWindow", imp_SDL_CreateWindow}, {"SDL_DestroyWindow", imp_SDL_DestroyWindow},
    {"SDL_ShowWindow", imp_SDL_ShowWindow}, {"SDL_SetWindowSize", imp_SDL_SetWindowSize},
    {"SDL_SetWindowPosition", imp_SDL_SetWindowPosition}, {"SDL_SetWindowIcon", imp_SDL_SetWindowIcon},
    {"SDL_GetWindowDisplayIndex", imp_SDL_GetWindowDisplayIndex},
    {"SDL_GetWindowTitle", imp_SDL_GetWindowTitle}, {"SDL_ShowMessageBox", imp_SDL_ShowMessageBox},
    {"SDL_GL_SetAttribute", imp_SDL_GL_SetAttribute}, {"SDL_GL_CreateContext", imp_SDL_GL_CreateContext},
    {"SDL_GL_DeleteContext", imp_SDL_GL_DeleteContext}, {"SDL_GL_MakeCurrent", imp_SDL_GL_MakeCurrent},
    {"SDL_GL_GetCurrentContext", imp_SDL_GL_GetCurrentContext},
    {"SDL_GL_GetCurrentWindow", imp_SDL_GL_GetCurrentWindow},
    {"SDL_GL_GetDrawableSize", imp_SDL_GL_GetDrawableSize},
    {"SDL_GL_SetSwapInterval", imp_SDL_GL_SetSwapInterval},
    {"SDL_GL_GetSwapInterval", imp_SDL_GL_GetSwapInterval},
    {"SDL_GL_GetProcAddress", imp_SDL_GL_GetProcAddress},
    {"SDL_GL_SwapWindow", imp_SDL_GL_SwapWindow},
    {"SDL_CreateRenderer", imp_SDL_CreateRenderer}, {"SDL_DestroyRenderer", imp_SDL_DestroyRenderer},
    {"SDL_CreateTextureFromSurface", imp_SDL_CreateTextureFromSurface},
    {"SDL_DestroyTexture", imp_SDL_DestroyTexture},
    {"SDL_RenderClear", imp_SDL_RenderClear}, {"SDL_RenderCopy", imp_SDL_RenderCopy},
    {"SDL_RenderPresent", imp_SDL_RenderPresent}, {"SDL_FreeSurface", imp_SDL_FreeSurface},
    {"SDL_RWFromFile", imp_SDL_RWFromFile}, {"SDL_LoadBMP_RW", imp_SDL_LoadBMP_RW},
    {"SDL_PumpEvents", imp_SDL_PumpEvents}, {"SDL_PeepEvents", imp_SDL_PeepEvents},
    {"SDL_EventState", imp_SDL_EventState}, {"SDL_ShowCursor", imp_SDL_ShowCursor},
    {"SDL_SetRelativeMouseMode", imp_SDL_SetRelativeMouseMode},
    {"SDL_GetRelativeMouseState", imp_SDL_GetRelativeMouseState},
    {"SDL_GetClipboardText", imp_SDL_GetClipboardText}, {"SDL_SetClipboardText", imp_SDL_SetClipboardText},
    {"SDL_NumJoysticks", imp_SDL_NumJoysticks}, {"SDL_IsGameController", imp_SDL_IsGameController},
    {"SDL_GameControllerOpen", imp_SDL_GameControllerOpen},
    {"SDL_GameControllerClose", imp_SDL_GameControllerClose},
    {"SDL_GameControllerEventState", imp_SDL_GameControllerEventState},
    {"SDL_GameControllerGetAttached", imp_SDL_GameControllerGetAttached},
    {"SDL_GameControllerGetAxis", imp_SDL_GameControllerGetAxis},
    {"SDL_GameControllerGetButton", imp_SDL_GameControllerGetButton},
    {"SDL_GameControllerGetJoystick", imp_SDL_GameControllerGetJoystick},
    {"SDL_HapticOpenFromJoystick", imp_SDL_HapticOpenFromJoystick},
    {"SDL_HapticClose", imp_SDL_HapticClose}, {"SDL_HapticQuery", imp_SDL_HapticQuery},
    {"SDL_HapticRumbleSupported", imp_SDL_HapticRumbleSupported},
    {"SDL_HapticRumbleInit", imp_SDL_HapticRumbleInit}, {"SDL_HapticRumblePlay", imp_SDL_HapticRumblePlay},
    {"SDL_HapticNewEffect", imp_SDL_HapticNewEffect}, {"SDL_HapticRunEffect", imp_SDL_HapticRunEffect},
    {"SDL_HapticDestroyEffect", imp_SDL_HapticDestroyEffect}, {"SDL_HapticStopAll", imp_SDL_HapticStopAll},
    {"SDL_OpenAudioDevice", imp_SDL_OpenAudioDevice},
    {"SDL_PauseAudioDevice", imp_SDL_PauseAudioDevice},
    {"SDL_CloseAudioDevice", imp_SDL_CloseAudioDevice},
    {NULL, NULL}
};

void ol_register_sdl2(void)
{
    ol_register(g_sdl2_exports);
}
