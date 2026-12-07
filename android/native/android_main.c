/*
 * android_main.c - SDL2 entry point on Android ARM64 for Outlast Clean-Room Lazy JIT.
 *
 * SDLActivity runs SDL_main on SDLThread with arguments returned by OutlastActivity.getArguments():
 *   argv[1] = game directory (containing Binaries/Linux/OLGame.x86_64, Engine/, OLGame/)
 *   argv[2] = writable user directory (saves, config, jit_cache, runtime.log)
 *   argv[3..] = optional UE3 flags (-resx=W, -resy=H, -nostartupmovies, ...)
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "ol.h"
#include <SDL.h>
#include <android/asset_manager.h>
#include <android/asset_manager_jni.h>
#include <android/log.h>
#include <jni.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/system_properties.h>
#include <unistd.h>

extern int ol_gles_mode;
extern int ol_glcheck;
extern volatile int32_t ol_touch_dx;
extern volatile int32_t ol_touch_dy;

static jobject g_asset_mgr_ref = NULL;
static AAssetManager *g_asset_mgr = NULL;

static void *android_aot_open(const char *filename, const uint8_t **out_ptr, size_t *out_len)
{
    if (!g_asset_mgr || !filename || !out_ptr || !out_len) return NULL;
    char rel[512];
    snprintf(rel, sizeof rel, "aot/%s", filename);
    AAsset *asset = AAssetManager_open(g_asset_mgr, rel, AASSET_MODE_BUFFER);
    if (!asset) return NULL;
    const void *buf = AAsset_getBuffer(asset);
    off_t len = AAsset_getLength(asset);
    if (!buf || len <= 0) {
        AAsset_close(asset);
        return NULL;
    }
    *out_ptr = (const uint8_t *)buf;
    *out_len = (size_t)len;
    __android_log_print(ANDROID_LOG_INFO, "outlast", "loaded APK AOT bundle %s (%zu bytes)", rel, (size_t)len);
    return (void *)asset;
}

static void android_aot_close(void *handle)
{
    if (handle) AAsset_close((AAsset *)handle);
}

JNIEXPORT void JNICALL
Java_ch_plum_outlast_OutlastActivity_nativeSetAssetManager(JNIEnv *env, jclass cls, jobject asset_mgr)
{
    (void)cls;
    if (g_asset_mgr_ref) {
        (*env)->DeleteGlobalRef(env, g_asset_mgr_ref);
        g_asset_mgr_ref = NULL;
        g_asset_mgr = NULL;
    }
    if (asset_mgr) {
        g_asset_mgr_ref = (*env)->NewGlobalRef(env, asset_mgr);
        g_asset_mgr = AAssetManager_fromJava(env, g_asset_mgr_ref);
    }
}

JNIEXPORT void JNICALL
Java_ch_plum_outlast_OutlastActivity_nativeInjectKey(JNIEnv *env, jclass cls, jint scancode, jboolean down)
{
    (void)env; (void)cls;
    SDL_Event ev;
    memset(&ev, 0, sizeof ev);
    ev.type = down ? SDL_KEYDOWN : SDL_KEYUP;
    ev.key.state = down ? SDL_PRESSED : SDL_RELEASED;
    ev.key.keysym.scancode = (SDL_Scancode)scancode;
    ev.key.keysym.sym = SDL_GetKeyFromScancode((SDL_Scancode)scancode);
    SDL_PushEvent(&ev);
}

JNIEXPORT void JNICALL
Java_ch_plum_outlast_OutlastActivity_nativeInjectMouseRel(JNIEnv *env, jclass cls, jint dx, jint dy)
{
    (void)env; (void)cls;
    __atomic_fetch_add(&ol_touch_dx, (int32_t)dx, __ATOMIC_RELAXED);
    __atomic_fetch_add(&ol_touch_dy, (int32_t)dy, __ATOMIC_RELAXED);
    SDL_Event ev;
    memset(&ev, 0, sizeof ev);
    ev.type = SDL_MOUSEMOTION;
    ev.motion.xrel = (Sint32)dx;
    ev.motion.yrel = (Sint32)dy;
    SDL_PushEvent(&ev);
}

JNIEXPORT void JNICALL
Java_ch_plum_outlast_OutlastActivity_nativeInjectMouseButton(JNIEnv *env, jclass cls, jint button, jboolean down)
{
    (void)env; (void)cls;
    SDL_Event ev;
    memset(&ev, 0, sizeof ev);
    ev.type = down ? SDL_MOUSEBUTTONDOWN : SDL_MOUSEBUTTONUP;
    ev.button.button = (Uint8)button;
    ev.button.state = down ? SDL_PRESSED : SDL_RELEASED;
    ev.button.clicks = 1;
    SDL_PushEvent(&ev);
}

static void env_from_property(void)
{
    char v[PROP_VALUE_MAX] = "";
    __system_property_get("debug.outlast.env", v);
    if (!v[0]) return;
    char *save = NULL;
    for (char *t = strtok_r(v, ";", &save); t; t = strtok_r(NULL, ";", &save)) {
        char *eq = strchr(t, '=');
        if (!eq) continue;
        *eq = 0;
        setenv(t, eq + 1, 1);
        __android_log_print(ANDROID_LOG_INFO, "outlast", "env %s=%s", t, eq + 1);
    }
}

typedef struct {
    int argc;
    char *argv[32];
    char elf_path[1280];
    int rc;
} game_launch_t;

static void *watchdog_thread(void *vp)
{
    (void)vp;
    sleep(28);
    if (ol_swap_frames == 0) {
        ol_log("[watch] no swap after 28s, dumping guest threads:");
        ol_dump_threads();
        sleep(6);
        if (ol_swap_frames == 0) {
            ol_log("[watch] still no swap after 34s:");
            ol_dump_threads();
        }
    }
    return NULL;
}

static void *game_thread(void *vp)
{
    game_launch_t *gl = (game_launch_t *)vp;
    if (ol_load_elf(gl->elf_path) != 0) {
        ol_log("[android] failed to load %s", gl->elf_path);
        gl->rc = 2;
        return NULL;
    }
    if (ol_glcheck || (getenv("OL_WATCHDOG") && atoi(getenv("OL_WATCHDOG")) != 0)) {
        pthread_t wt;
        if (pthread_create(&wt, NULL, watchdog_thread, NULL) == 0) pthread_detach(wt);
    }
    gl->rc = ol_run(gl->argc, gl->argv);
    return NULL;
}

__attribute__((visibility("default"))) int SDL_main(int argc, char *argv[])
{
    env_from_property();
    snprintf(ol_gamedir, sizeof ol_gamedir, "%s",
             argc > 1 ? argv[1] : "/sdcard/Android/data/ch.plum.outlast/files/game");
    snprintf(ol_userdir, sizeof ol_userdir, "%s",
             argc > 2 ? argv[2] : "/sdcard/Android/data/ch.plum.outlast/files/user");
    mkdir(ol_userdir, 0777);

    char logp[1200];
    snprintf(logp, sizeof logp, "%s/runtime.log", ol_userdir);
    unlink(logp);
    setenv("OL_LOGFILE", logp, 0);

    if (getenv("OL_TRACE")) ol_trace = atoi(getenv("OL_TRACE"));
    if (getenv("OL_GLCHECK") && atoi(getenv("OL_GLCHECK")) != 0) ol_glcheck = 1;
    ol_gles_mode = 1;

    char bindir[1200];
    snprintf(bindir, sizeof bindir, "%s/Binaries/Linux", ol_gamedir);
    if (chdir(bindir) != 0) {
        ol_log("[android] warning: chdir(%s) failed", bindir);
    }

    ol_log("[android] game=%s user=%s", ol_gamedir, ol_userdir);
    SDL_SetHint(SDL_HINT_ORIENTATIONS, "LandscapeLeft LandscapeRight");

    ol_jit_set_aot_asset_hooks((void *)(uintptr_t)android_aot_open,
                               (void *)(uintptr_t)android_aot_close);

    ol_register_libc();
    ol_register_media();
    ol_register_sdl2();
    ol_register_gl();

    static game_launch_t gl;
    memset(&gl, 0, sizeof gl);
    snprintf(gl.elf_path, sizeof gl.elf_path, "%s/OLGame.x86_64", bindir);
    gl.argv[gl.argc++] = gl.elf_path;
    for (int i = 3; i < argc && gl.argc < 30; i++) {
        gl.argv[gl.argc++] = argv[i];
    }
    gl.argv[gl.argc] = NULL;

    /* Dedicated pthread with 16 MB host stack for Cranelift ARM64 JIT compilation. */
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setstacksize(&at, 16u << 20);
    pthread_t th;
    if (pthread_create(&th, &at, game_thread, &gl) != 0) {
        ol_log("[android] pthread_create failed");
        return 1;
    }
    pthread_attr_destroy(&at);
    pthread_join(th, NULL);
    ol_log("[android] game exited rc=%d", gl.rc);
    _exit(gl.rc);
    return gl.rc;
}
