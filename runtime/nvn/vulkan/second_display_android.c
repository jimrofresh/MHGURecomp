// The bottom screen (bottom_hud.c) on Android's second display: a dual-screen handheld's other screen (AYN Thor, AYANEO
// Pocket DS...), or any display Android offers for a presentation. DualScreen.java shows an android.app.Presentation
// there with a SurfaceView and hands its Surface over; a thread of this file copies the panel's picture
// (second_display_compose) into it (ANativeWindow_lock: a CPU copy, so nothing here touches the game's Vulkan device or
// waits for it), and the view's touches come back here for the panels.
//   [Dual Screen] SecondDisplay = On (settings menu, Android tab), Panels, Background, Wallpaper: config.c
// With the setting off, or no second display, g_bottom_hud_on stays false: the frame path then costs one branch.
// The picture is made at the panel surface's size, again when it changes (bottom_hud.c remakes its images).
//   [Dual Screen] SwapScreens: the other way round, for devices whose second display is the top screen (the Retroid
// Dual Screen add-on). The Presentation then holds the game's picture: its surface goes to the renderer
// (second_display_game_window: device.c moves the game's swapchain there at its next frame, and back), and the bottom
// screen goes on a SurfaceView over SDL's in the activity. Java also tells SDL the game's window has the
// Presentation's size and passes its touches on to SDL, so the game, its menus and its touches follow the picture.
#include <dlfcn.h>
#include "../../config.h"
#if defined(MHGU_DUAL_SCREEN) && defined(__ANDROID__)
#include <android/native_window.h>
#include <android/native_window_jni.h>
#include <jni.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <SDL3/SDL.h>

#include "../../rt.h"
#include "bottom_hud.h"
#include "second_display.h"

#define SD_LOG(...) LOG("[second-display] " __VA_ARGS__)

static pthread_mutex_t win_lock = PTHREAD_MUTEX_INITIALIZER;
static bool wait_kick(long ms);
static ANativeWindow *win;  // the bottom screen's surface, NULL none (win_lock)
static bool win_fresh;      // a new surface: the picture goes on it at once, new or not (win_lock)
static _Atomic uint32_t surf_w, surf_h;  // the view's size in pixels: touches come in those, and the picture's size
static uint32_t pic_w, pic_h;            // the picture's (bottom_hud_set_size), the surface's (panel thread)
static uint32_t *frame;                  // the picture as the panel shows it, pic_w x pic_h (panel thread)
static pthread_t thread;
static bool thread_started;
// SwapScreens: the game's window on the second display, held, NULL none (win_lock); the one the renderer has its
// surface on (second_display_game_window_using)
static ANativeWindow *game_win;
static _Atomic(void *) game_in_use;
static _Atomic(void *) bottom_in_use;  // (the window the renderer's own swapchain is on: bottom_present.c)

bool second_display_event(const union SDL_Event *e) { (void)e; return false; }
bool second_display_window_open(void) { return false; }

// MHGU_BOTTOM_PREROTATE=90|270 (env.txt): the picture goes into the buffers turned, and the buffers are marked turned
// back (ANativeWindow_setBuffersTransform), so the display hardware needn't rotate the layer itself. The AYN Thor's
// bottom panel is 1080x1240 mounted sideways: rotated by the hardware, the layer showed a faint vertical seam down the
// middle (where the hardware splits it in two), on the status panel's bars (2026-12-18). 0 or unset: as before.
static int prerotate = -1;
static bool prerotate_was;  // (a transform was set on the surface)
static int prerotate_mode(void) {
    if (prerotate < 0) {
        const char *e = getenv("MHGU_BOTTOM_PREROTATE");
        prerotate = e && atoi(e) == 90 ? 90 : e && atoi(e) == 270 ? 270 : 0;
        if (prerotate) SD_LOG("pre-rotating the bottom picture by %d\n", prerotate);
    }
    return prerotate;
}
// (in libnativewindow, which the build doesn't link: looked up once)
static int32_t set_transform(ANativeWindow *w, int32_t t) {
    static int32_t (*fn)(ANativeWindow *, int32_t);
    static bool looked;
    if (!looked) {
        looked = true;
        void *lib = dlopen("libnativewindow.so", RTLD_NOW);
        if (lib) fn = (int32_t (*)(ANativeWindow *, int32_t))dlsym(lib, "ANativeWindow_setBuffersTransform");
        if (!fn) SD_LOG("no ANativeWindow_setBuffersTransform: the bottom picture is not pre-rotated\n");
    }
    return fn ? fn(w, t) : -1;
}
static void set_geometry(void) {
    int r = prerotate_mode();
    if (!r) {
        ANativeWindow_setBuffersGeometry(win, (int32_t)pic_w, (int32_t)pic_h, WINDOW_FORMAT_RGBA_8888);
        if (prerotate_was) set_transform(win, 0);
        return;
    }
    if (set_transform(win, r == 90 ? ANATIVEWINDOW_TRANSFORM_ROTATE_90 : ANATIVEWINDOW_TRANSFORM_ROTATE_270) != 0) {
        prerotate = 0;  // (not supported here: as before)
        ANativeWindow_setBuffersGeometry(win, (int32_t)pic_w, (int32_t)pic_h, WINDOW_FORMAT_RGBA_8888);
        return;
    }
    prerotate_was = true;
    ANativeWindow_setBuffersGeometry(win, (int32_t)pic_h, (int32_t)pic_w, WINDOW_FORMAT_RGBA_8888);
}

// frame onto the surface (win_lock held). Its buffers are pic_w x pic_h RGBA_8888, the bytes as frame holds them (or
// pic_h x pic_w, the picture turned: prerotate_mode).
static void post(void) {
    ANativeWindow_Buffer b;
    if (ANativeWindow_lock(win, &b, NULL) != 0) return;
    int r = prerotate_mode();
    uint32_t *dst = (uint32_t *)b.bits, st = (uint32_t)b.stride;
    if (r && (uint32_t)b.width == pic_h && (uint32_t)b.height == pic_w) {
        // (shown turned by r clockwise, the buffer must hold the picture turned the other way: picture pixel u, v at
        // buffer x, y = v, w-1-u for 90, h-1-v, u for 270)
        for (uint32_t v = 0; v < pic_h; v++) {
            const uint32_t *row = frame + (size_t)v * pic_w;
            if (r == 90)
                for (uint32_t u = 0; u < pic_w; u++) dst[(size_t)(pic_w - 1 - u) * st + v] = row[u];
            else
                for (uint32_t u = 0; u < pic_w; u++) dst[(size_t)u * st + (pic_h - 1 - v)] = row[u];
        }
    } else {
        uint32_t w = (uint32_t)b.width < pic_w ? (uint32_t)b.width : pic_w, h = (uint32_t)b.height < pic_h ? (uint32_t)b.height : pic_h;
        for (uint32_t v = 0; v < h; v++) memcpy(dst + (size_t)v * st, frame + (size_t)v * pic_w, (size_t)w * 4);
    }
    ANativeWindow_unlockAndPost(win);
}

// The panel's thread, as often as the game's frame rate cap (FPS: 30 at 30) up to 60 a second: the picture onto the
// surface when it changed, or when the surface is new; a new picture size first when the surface's changed (the bottom
// screen moved to the other screen: SwapScreens). Woken on a fixed schedule: a sleep of a whole period after each
// picture's work (6 ms on the Thor) made it 44 a second, unevenly (2026-12-19).
static void *panel_thread(void *arg) {
    (void)arg;
    SecondDisplayState st = {0};
    bool resized = false;
    struct timespec next;
    clock_gettime(CLOCK_MONOTONIC, &next);
    for (;;) {
        float fps = config_live_fps();
        long period = (long)(1e9f / (fps >= 60.0f || fps < 1.0f ? 60.0f : fps));
        next.tv_nsec += period;
        if (next.tv_nsec >= 1000000000L) next.tv_nsec -= 1000000000L, next.tv_sec++;
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        long long late = (now.tv_sec - next.tv_sec) * 1000000000LL + (now.tv_nsec - next.tv_nsec);
        if (late > period) next = now;  // (behind by more than a period (a stall): from now, not a burst to catch up)
        else clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL);
        if (!g_bottom_hud_on) { st.empty_shown = false; continue; }
        uint32_t w = atomic_load(&surf_w), h = atomic_load(&surf_h);
        if (w && h && (w != pic_w || h != pic_h)) {
            uint32_t *f = calloc((size_t)w * h, 4);
            if (f) {
                free(frame);
                frame = f, pic_w = w, pic_h = h, resized = true;
                st = (SecondDisplayState){0};  // (all of it drawn again at the new size)
            }
        }
        if (!frame) continue;
        {  // (the renderer puts the picture on the bottom screen: bottom_present.c. Here only the pictures out of a quest)
            static bool gpu_was;
            bool gpu = bottom_present_wanted();
            if (gpu != gpu_was) {
                gpu_was = gpu;
                st = (SecondDisplayState){0}, resized = true;  // (to the window here: all of it again)
                if (!gpu) SD_LOG("the panel thread puts the picture on the bottom screen\n");
            }
            if (gpu) {
                // (the renderer shows the quest's pictures itself: here only the background, the title's prompt and
                // the wallpaper, which change with the game's state (the renderer kicks this thread), a fade, or a
                // setting. Waking 60 times a second only to find nothing new: once a second, or each frame of a fade)
                bool drew = second_display_compose(frame, pic_w, pic_h, &st);
                if (drew || resized) bottom_present_picture(frame, pic_w, pic_h);
                resized = false;
                if (!drew) {
                    wait_kick(1000);
                    clock_gettime(CLOCK_MONOTONIC, &next);  // (the schedule from now: no burst after the sleep)
                }
                continue;
            }
        }
        struct timespec t0, t1, t2;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        bool drawn = false, posted = false;
        pthread_mutex_lock(&win_lock);
        // (a new game picture, the surface as it was, not turned: composed straight into the surface's buffer, without a
        // copy of its own first. frame then keeps an older picture, which only a new surface shows, until the next)
        if (win && !win_fresh && !resized && !prerotate_mode() && bottom_hud_ready(st.hud_seq)) {
            ANativeWindow_Buffer b;
            if (ANativeWindow_lock(win, &b, NULL) == 0) {
                if ((uint32_t)b.width == pic_w && (uint32_t)b.height == pic_h)
                    drawn = second_display_compose_hud((uint32_t *)b.bits, (uint32_t)b.stride, pic_w, pic_h, &st);
                ANativeWindow_unlockAndPost(win);
                posted = drawn;
            }
        }
        pthread_mutex_unlock(&win_lock);
        clock_gettime(CLOCK_MONOTONIC, &t1);
        if (!posted) {
            if (!drawn) drawn = second_display_compose(frame, pic_w, pic_h, &st);
            clock_gettime(CLOCK_MONOTONIC, &t1);
            pthread_mutex_lock(&win_lock);
            if (win && (win_fresh || resized)) set_geometry();
            posted = win && (drawn || win_fresh || resized);
            if (posted) post(), win_fresh = false, resized = false;
            pthread_mutex_unlock(&win_lock);
        }
        clock_gettime(CLOCK_MONOTONIC, &t2);
        {  // (the panel thread's cost: every 10 s, its pictures and the time composing and posting them took)
            static double compose_ms, post_ms;
            static int frames, pictures;
            static struct timespec since;
            if (!since.tv_sec) since = t0;
            frames++;
            if (drawn) pictures++, compose_ms += (t1.tv_sec - t0.tv_sec) * 1e3 + (t1.tv_nsec - t0.tv_nsec) / 1e6;
            if (posted) post_ms += (t2.tv_sec - t1.tv_sec) * 1e3 + (t2.tv_nsec - t1.tv_nsec) / 1e6;
            if (t0.tv_sec - since.tv_sec >= 10) {
                SD_LOG("panel thread: %d pictures in %d ticks, compose %.2f ms, post %.2f ms each\n", pictures, frames,
                       pictures ? compose_ms / pictures : 0.0, pictures ? post_ms / pictures : 0.0);
                compose_ms = post_ms = 0, frames = pictures = 0, since = t0;
            }
        }
    }
    return NULL;
}

// The bottom screen is on while the setting is and a surface is there (win_lock held).
static void update_on(void) {
    if (getenv("MHGU_BOTTOM_HUD_TEST")) return;  // (test mode: on without a panel, bottom_hud.c)
    bool on = g_config.second_display && win != NULL;
    if (on != g_bottom_hud_on) SD_LOG("%s\n", on ? "on: the panels' HUD parts leave the main screen" : "off: the HUD is all on the main screen");
    if (!on) bottom_hud_touch(false, 0, 0);  // (nothing held from a finger that was on it)
    g_bottom_hud_on = on;
}

// ---- Java: DualScreen.java
// The class through the activity's class loader (a thread the runtime made only sees the system's classes with FindClass),
// once.
static jclass dual_class(JNIEnv *env) {
    static jclass cls;
    if (cls) return cls;
    jobject act = (jobject)SDL_GetAndroidActivity();
    if (!act) return NULL;
    jclass ac = (*env)->GetObjectClass(env, act);
    jobject loader = (*env)->CallObjectMethod(env, act, (*env)->GetMethodID(env, ac, "getClassLoader", "()Ljava/lang/ClassLoader;"));
    jclass lc = (*env)->FindClass(env, "java/lang/ClassLoader");
    jstring name = (*env)->NewStringUTF(env, "io.github.morerokk.mhgurecomp.DualScreen");
    jclass c = (jclass)(*env)->CallObjectMethod(env, loader, (*env)->GetMethodID(env, lc, "loadClass", "(Ljava/lang/String;)Ljava/lang/Class;"), name);
    if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env), c = NULL;
    if (c) cls = (jclass)(*env)->NewGlobalRef(env, c);
    (*env)->DeleteLocalRef(env, name);
    (*env)->DeleteLocalRef(env, lc);
    (*env)->DeleteLocalRef(env, loader);
    (*env)->DeleteLocalRef(env, ac);
    if (c) (*env)->DeleteLocalRef(env, c);
    (*env)->DeleteLocalRef(env, act);
    return cls;
}

// (the UI thread: SDL's own, which Java made)
void second_display_tick(void) {
    if (!config_second_display_take_request()) return;
    pthread_mutex_lock(&win_lock);
    update_on();
    pthread_mutex_unlock(&win_lock);
    JNIEnv *env = (JNIEnv *)SDL_GetAndroidJNIEnv();
    jclass c = env ? dual_class(env) : NULL;
    jmethodID m = c ? (*env)->GetStaticMethodID(env, c, "want", "(ZZ)V") : NULL;
    if (!m) {
        if (env && (*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
        SD_LOG("DualScreen isn't in this APK\n");
        return;
    }
    (*env)->CallStaticVoidMethod(env, c, m, (jboolean)(g_config.second_display != 0), (jboolean)(g_config.swap_screens != 0));
    if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
}

JNIEXPORT void JNICALL Java_io_github_morerokk_mhgurecomp_DualScreen_nativeAvailable(JNIEnv *env, jclass cls, jboolean yes) {
    (void)env, (void)cls;
    if (config_second_display_available() != (yes != 0)) SD_LOG("%s\n", yes ? "a second display is there" : "no second display");
    config_set_second_display_available(yes != 0);
}

// The bottom screen's surface (UI thread): the Presentation's, or with SwapScreens the view over SDL's in the activity;
// a new one or its new size, or NULL when it goes (dismissed, display gone).
JNIEXPORT void JNICALL Java_io_github_morerokk_mhgurecomp_DualScreen_nativeSurface(JNIEnv *env, jclass cls, jobject surface, jint w, jint h) {
    (void)cls;
    pthread_mutex_lock(&win_lock);
    ANativeWindow *old = win;
    win = NULL;
    if (surface && w > 0 && h > 0) {
        win = ANativeWindow_fromSurface(env, surface);
        if (win) {
            atomic_store(&surf_w, (uint32_t)w), atomic_store(&surf_h, (uint32_t)h);
            bottom_hud_set_size((uint32_t)w, (uint32_t)h);  // (the HUD's images follow; the panel thread its picture)
            win_fresh = true;
            if (!thread_started && pthread_create(&thread, NULL, panel_thread, NULL) == 0)
                pthread_setname_np(thread, "BottomScreen"), pthread_detach(thread), thread_started = true;
            SD_LOG("surface %dx%d\n", w, h);
            second_display_kick();
        }
    }
    if (win == old && old) ANativeWindow_release(old), old = NULL;  // (the same window: the new hold is enough)
    update_on();
    pthread_mutex_unlock(&win_lock);
    if (old) {
        // (the renderer's swapchain on it, if there is one, let go first: Android asks that before surfaceDestroyed
        // returns. The renderer drops it at its next frame)
        for (int i = 0; i < 100 && atomic_load(&bottom_in_use) == old; i++) {
            struct timespec ms10 = {0, 10000000L};
            nanosleep(&ms10, NULL);
        }
        if (atomic_load(&bottom_in_use) == old) SD_LOG("the renderer hasn't let go of the bottom screen's window yet\n");
        ANativeWindow_release(old);
    }
}

// ---- SwapScreens: the game's picture on the second display
void *second_display_game_window(void) {
    pthread_mutex_lock(&win_lock);
    ANativeWindow *w = game_win;
    if (w) ANativeWindow_acquire(w);
    pthread_mutex_unlock(&win_lock);
    return w;
}

void second_display_game_window_using(void *window) { atomic_store(&game_in_use, window); }

void *second_display_bottom_window(void) {
    pthread_mutex_lock(&win_lock);
    ANativeWindow *w = win;
    if (w) ANativeWindow_acquire(w);
    pthread_mutex_unlock(&win_lock);
    return w;
}
void second_display_bottom_window_using(void *window) { atomic_store(&bottom_in_use, window); }

static pthread_mutex_t kick_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t kick_cond = PTHREAD_COND_INITIALIZER;
static bool kicked;
void second_display_kick(void) {
    pthread_mutex_lock(&kick_lock);
    kicked = true;
    pthread_cond_signal(&kick_cond);
    pthread_mutex_unlock(&kick_lock);
}
// (panel thread) Until a kick, or ms: false when the time ran out.
static bool wait_kick(long ms) {
    struct timespec until;
    clock_gettime(CLOCK_MONOTONIC, &until);
    until.tv_sec += ms / 1000, until.tv_nsec += (ms % 1000) * 1000000L;
    if (until.tv_nsec >= 1000000000L) until.tv_nsec -= 1000000000L, until.tv_sec++;
    pthread_mutex_lock(&kick_lock);
    while (!kicked && pthread_cond_timedwait_monotonic_np(&kick_cond, &kick_lock, &until) == 0) {}
    bool k = kicked;
    kicked = false;
    pthread_mutex_unlock(&kick_lock);
    return k;
}

// The Presentation's surface while it holds the game (UI thread): a new one, or NULL when it goes. Java has given SDL
// its size first (or SDL's own back). A surface that goes is used no more once this returns: the renderer moves the
// game back to SDL's window at its next frame, waited for here a little (Android asks that of surfaceDestroyed; the
// hold keeps the window valid if the renderer is slower than that, its frames then failing until it moves).
JNIEXPORT void JNICALL Java_io_github_morerokk_mhgurecomp_DualScreen_nativeGameSurface(JNIEnv *env, jclass cls, jobject surface, jint w, jint h) {
    (void)cls;
    ANativeWindow *now = surface && w > 0 && h > 0 ? ANativeWindow_fromSurface(env, surface) : NULL;
    pthread_mutex_lock(&win_lock);
    ANativeWindow *old = game_win;
    game_win = now;
    pthread_mutex_unlock(&win_lock);
    if (now == old) {  // (the same surface, a new size: the renderer sees it from the swapchain)
        if (now) ANativeWindow_release(now);
        return;
    }
    if (now) SD_LOG("the game on the second display (%dx%d)\n", w, h);
    if (old) {
        if (!now) SD_LOG("the game back on its own screen\n");
        for (int i = 0; i < 100 && atomic_load(&game_in_use) == old; i++) {
            struct timespec ms10 = {0, 10000000L};
            nanosleep(&ms10, NULL);
        }
        if (atomic_load(&game_in_use) == old) SD_LOG("the renderer hasn't let go of the second display's window yet\n");
        ANativeWindow_release(old);
    }
}

// A finger on the Presentation's view (UI thread), in its pixels, or lifted.
JNIEXPORT void JNICALL Java_io_github_morerokk_mhgurecomp_DualScreen_nativeTouch(JNIEnv *env, jclass cls, jboolean down, jfloat x, jfloat y) {
    (void)env, (void)cls;
    uint32_t sw = atomic_load(&surf_w), sh = atomic_load(&surf_h), pw, ph;
    bottom_hud_size(&pw, &ph);
    if (!g_bottom_hud_on || !sw || !sh || !pw || !ph) return;
    float u = x * (float)pw / (float)sw, v = y * (float)ph / (float)sh;
    if (u < 0) u = 0;
    if (v < 0) v = 0;
    bottom_hud_touch(down != 0, (uint32_t)u, (uint32_t)v);
}
#endif
