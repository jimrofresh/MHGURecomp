// The bottom screen's panel as every platform shows it (second_display.h): the game's bottom picture (bottom_hud.c), the
// background before and after a quest, the wallpapers. Putting it on a display is second_display_android.c's and
// second_display_desktop.c's.
#include "../../config.h"
#ifdef MHGU_DUAL_SCREEN
#include <dirent.h>
#include <unistd.h>
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <SDL3/SDL.h>

#include "../../rt.h"
#include "bottom_hud.h"
#include "../../romfs.h"
#include "second_display.h"

#define SD_LOG(...) LOG("[second-display] " __VA_ARGS__)

// ---- the wallpapers ([Dual Screen] Background = Wallpaper: Wallpaper names a BMP in wallpapers/, empty each in turn),
// loaded once when the setting changes, in the picture's own RGBA layout
#define WALLPAPERS_MAX 16
#define WALLPAPER_SECONDS 30
#define WALLPAPER_FADE_MS 1000  // (each change fades from one to the next over this time)
static uint32_t *wallpapers[WALLPAPERS_MAX];
static int nwallpapers;

// One BMP of wallpapers/ into w x h, scaled to cover and cropped at its centre. NULL: no such file.
static uint32_t *load_wallpaper(const char *file, uint32_t w, uint32_t h) {
    // (an absolute path: on Android SDL opens a relative one from the APK's assets, not the files folder, the working
    // directory, so no wallpaper ever loaded there)
    char path[320], cwd[256];
    if (!getcwd(cwd, sizeof cwd)) cwd[0] = 0;
    snprintf(path, sizeof path, "%s%swallpapers/%s", cwd, cwd[0] ? "/" : "", file);
    SDL_Surface *bmp = SDL_LoadBMP(path);
    SDL_Surface *img = bmp ? SDL_ConvertSurface(bmp, SDL_PIXELFORMAT_RGBA32) : NULL;
    if (bmp) SDL_DestroySurface(bmp);
    if (!img) { SD_LOG("no wallpaper (%s): %s\n", path, SDL_GetError()); return NULL; }
    uint32_t *px = malloc((size_t)w * h * 4);
    if (px) {
        float k = fmaxf((float)w / (float)img->w, (float)h / (float)img->h);
        float x0 = ((float)img->w - (float)w / k) * 0.5f, y0 = ((float)img->h - (float)h / k) * 0.5f;
        for (uint32_t v = 0; v < h; v++) {
            const uint32_t *row = (const uint32_t *)((const uint8_t *)img->pixels + (size_t)img->pitch * (uint32_t)(y0 + (float)v / k));
            for (uint32_t u = 0; u < w; u++) px[v * w + u] = row[(uint32_t)(x0 + (float)u / k)] | 0xff000000u;
        }
        SD_LOG("wallpaper %s %dx%d\n", path, img->w, img->h);
    }
    SDL_DestroySurface(img);
    return px;
}

// One BMP of wallpapers/ at height h and its own shape (its width into *w). NULL: no such file.
static uint32_t *load_wallpaper_tall(const char *file, uint32_t h, uint32_t *w) {
    char path[320], cwd[256];
    if (!getcwd(cwd, sizeof cwd)) cwd[0] = 0;
    snprintf(path, sizeof path, "%s%swallpapers/%s", cwd, cwd[0] ? "/" : "", file);
    SDL_Surface *bmp = SDL_LoadBMP(path);
    SDL_Surface *img = bmp ? SDL_ConvertSurface(bmp, SDL_PIXELFORMAT_RGBA32) : NULL;
    if (bmp) SDL_DestroySurface(bmp);
    if (!img) return NULL;
    *w = (uint32_t)((uint64_t)img->w * h / (uint32_t)img->h);
    uint32_t *px = *w ? malloc((size_t)*w * h * 4) : NULL;
    if (px) {
        float k = (float)h / (float)img->h;
        for (uint32_t v = 0; v < h; v++) {
            const uint32_t *row = (const uint32_t *)((const uint8_t *)img->pixels + (size_t)img->pitch * (uint32_t)((float)v / k));
            for (uint32_t u = 0; u < *w; u++) px[v * *w + u] = row[(uint32_t)((float)u / k)] | 0xff000000u;
        }
    }
    SDL_DestroySurface(img);
    return px;
}

static int by_name(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

// The [Dual Screen] Wallpaper, or when it is empty each BMP of wallpapers/ (by name), at most max, into out. Their count:
// 0 when Background is not Wallpaper or no file loads.
static int load_wallpapers(uint32_t w, uint32_t h, uint32_t **out, int max) {
    if (g_config.bottom_background != BOTTOM_BG_WALLPAPER || max < 1) return 0;
    if (g_config.bottom_wallpaper[0]) return (*out = load_wallpaper(g_config.bottom_wallpaper, w, h)) != NULL;
    char *names[WALLPAPERS_MAX];
    int n = 0;
    DIR *d = opendir("wallpapers");
    if (!d) { SD_LOG("no wallpapers folder: %s\n", strerror(errno)); return 0; }
    for (struct dirent *e; (e = readdir(d)) && n < WALLPAPERS_MAX;) {
        size_t len = strlen(e->d_name);
        if (len > 4 && !strcasecmp(e->d_name + len - 4, ".bmp")) names[n++] = strdup(e->d_name);
    }
    closedir(d);
    qsort(names, (size_t)n, sizeof names[0], by_name);
    int got = 0;
    for (int i = 0; i < n; i++) {
        if (got < max && names[i] && (out[got] = load_wallpaper(names[i], w, h))) got++;
        free(names[i]);
    }
    return got;
}

// out = a faded towards b by t / 256 (opaque RGBA8), two channels per multiply.
static void blend_wallpapers(uint32_t *out, const uint32_t *a, const uint32_t *b, size_t n, uint32_t t) {
    for (size_t i = 0; i < n; i++) {
        uint32_t x = a[i], y = b[i];
        uint32_t rb = (((x & 0xff00ffu) * (256 - t) + (y & 0xff00ffu) * t) >> 8) & 0xff00ffu;
        uint32_t g = (((x & 0xff00u) * (256 - t) + (y & 0xff00u) * t) >> 8) & 0xff00u;
        out[i] = 0xff000000u | rb | g;
    }
}

static const uint32_t *chosen_wallpaper(uint32_t w, uint32_t h, bool *changed) {
    static int background = -1, shown, from = -1;  // (from: the one fading out, -1 none)
    static char name[sizeof g_config.bottom_wallpaper];
    static uint64_t shown_at;
    static uint32_t *faded;  // (the picture between the two while they fade)
    static uint32_t lw, lh;  // (the size they were loaded at: a window the player resizes loads them again)
    uint64_t now = SDL_GetTicks();
    *changed = false;
    if (background != g_config.bottom_background || strcmp(name, g_config.bottom_wallpaper) || w != lw || h != lh) {
        bool resized = background == g_config.bottom_background && !strcmp(name, g_config.bottom_wallpaper);
        background = g_config.bottom_background, lw = w, lh = h;
        snprintf(name, sizeof name, "%s", g_config.bottom_wallpaper);
        for (int i = 0; i < nwallpapers; i++) free(wallpapers[i]);
        nwallpapers = load_wallpapers(w, h, wallpapers, WALLPAPERS_MAX);
        free(faded);
        faded = nwallpapers > 1 ? malloc((size_t)w * h * 4) : NULL;
        if (!resized || shown >= nwallpapers) shown = 0, shown_at = now;  // (a setting change shows the new one at once;
        from = -1, *changed = true;                                         // a resize keeps the one shown)
    } else if (nwallpapers > 1 && faded && now - shown_at >= WALLPAPER_SECONDS * 1000u) {
        from = shown, shown = (shown + 1) % nwallpapers, shown_at = now;
    }
    if (from >= 0) {  // (fading: a new picture every call until it is done)
        *changed = true;
        uint64_t t = now - shown_at;
        if (t < WALLPAPER_FADE_MS) {
            blend_wallpapers(faded, wallpapers[from], wallpapers[shown], (size_t)w * h, (uint32_t)(t * 256 / WALLPAPER_FADE_MS));
            return faded;
        }
        from = -1;
    }
    return nwallpapers ? wallpapers[shown] : NULL;
}

// [Dual Screen] SceneWallpapers (with Background = Wallpaper): each scene its own picture, as MHXX's bottom screen
// changes with the scene, from these files in wallpapers/ (the MHXX ones made from the player's own copy). A scene
// whose file isn't there shows the Wallpaper setting's. Each loaded once, at the panel's size. The loading picture
// has a second one, for a mod's loading screen (romfs_loading_modded: Starry Night's, always night), matching the top
// screen's; without that file, the first.
static const char *const scene_files[SCENES] = {
    [SCENE_TITLE] = "mhxx_title_bottom.bmp", [SCENE_LOADING] = "mhxx_loading_mural.bmp", [SCENE_RESULTS] = "mhxx_stone_wall.bmp",
    [SCENE_QUEST] = "mhxx_quest_board.bmp", [SCENE_VILLAGE] = "mhxx_guild_hall.bmp",
    [SCENE_QUEST_SELECT] = "mhxx_quest_board.bmp", [SCENE_STARTUP] = "mhxx_stone_wall.bmp"};
#define LOADING_NIGHT_FILE "mhxx_loading_mural_night.bmp"
static const uint32_t *scene_wallpaper(uint32_t w, uint32_t h) {
    static uint32_t *pic[SCENES], *night_pic, pw, ph;
    static bool tried[SCENES], tried_night;
    if (pw != w || ph != h) {
        for (int i = 0; i < SCENES; i++) free(pic[i]), pic[i] = NULL, tried[i] = false;
        free(night_pic), night_pic = NULL, tried_night = false;
        pw = w, ph = h;
    }
    int sc = bottom_hud_scene();
    bool night = sc == SCENE_LOADING && romfs_loading_modded();
    if (!tried[sc]) tried[sc] = true, pic[sc] = load_wallpaper(scene_files[sc], w, h);
    if (night && !tried_night) tried_night = true, night_pic = load_wallpaper(LOADING_NIGHT_FILE, w, h);
    if (night && !night_pic) night = false;
#ifdef __ANDROID__
    {  // (the loading pictures whole too, for the renderer to scroll with the top screen's: bottom_present.c)
        static uint32_t *whole[2], ww[2], wh;
        static bool tried_whole[2];
        if (wh != h) {
            bottom_present_scroll_picture(NULL, 0, 0);
            for (int i = 0; i < 2; i++) free(whole[i]), whole[i] = NULL, tried_whole[i] = false;
            wh = h;
        }
        if (sc == SCENE_LOADING) {
            int k = night;
            if (!tried_whole[k])
                tried_whole[k] = true, whole[k] = load_wallpaper_tall(k ? LOADING_NIGHT_FILE : scene_files[SCENE_LOADING], h, &ww[k]);
            if (whole[k] && ww[k] > w) bottom_present_scroll_picture(whole[k], ww[k], h);
            else bottom_present_scroll_picture(NULL, 0, 0);
        }
    }
#endif
    return night ? night_pic : pic[sc];
}

const uint32_t *second_display_wallpaper(uint32_t w, uint32_t h, bool *changed) {
    static const uint32_t *last;
    const uint32_t *p = chosen_wallpaper(w, h, changed);
    if (g_config.bottom_background == BOTTOM_BG_WALLPAPER && g_config.bottom_scene_wallpapers) {
        const uint32_t *sp = scene_wallpaper(w, h);
        if (sp) p = sp;
    }
    if (p != last) *changed = true, last = p;  // (another scene, another picture: the background drawn again)
    return p;
}

// ---- [Dual Screen] PanelBorders = MHXX: its art (panels/mhxx.bmp, made from the player's own copy of MHXX: the
// layout in bottom_hud.c), loaded when the setting turns to MHXX, and its board and frames at the picture's size
#define MHXX_ART_W 320
#define MHXX_ART_H 232
static uint32_t *mhxx_art;
static const uint32_t *mhxx_picture(uint32_t w, uint32_t h) {
    static int mode = -1;
    static uint32_t *ov, ow, oh, gen;
    if (mode != g_config.bottom_panel_borders) {
        mode = g_config.bottom_panel_borders;
        free(mhxx_art), mhxx_art = NULL;
        free(ov), ov = NULL;
        if (mode == BORDERS_MHXX) {
            char path[320], cwd[256];
            if (!getcwd(cwd, sizeof cwd)) cwd[0] = 0;
            snprintf(path, sizeof path, "%s%spanels/mhxx.bmp", cwd, cwd[0] ? "/" : "");  // (absolute: load_wallpaper)
            SDL_Surface *bmp = SDL_LoadBMP(path);
            SDL_Surface *img = bmp ? SDL_ConvertSurface(bmp, SDL_PIXELFORMAT_RGBA32) : NULL;
            if (bmp) SDL_DestroySurface(bmp);
            if (!img) SD_LOG("no MHXX panel art (%s): %s; the panels as Simple\n", path, SDL_GetError());
            else if (img->w != MHXX_ART_W || img->h != MHXX_ART_H) SD_LOG("%s is %dx%d, not %dx%d: not used\n", path, img->w, img->h, MHXX_ART_W, MHXX_ART_H);
            else if ((mhxx_art = malloc(MHXX_ART_W * MHXX_ART_H * 4)))
                for (int y = 0; y < MHXX_ART_H; y++)
                    memcpy(mhxx_art + y * MHXX_ART_W, (const uint8_t *)img->pixels + (size_t)img->pitch * y, MHXX_ART_W * 4);
            if (img) SDL_DestroySurface(img);
            if (mhxx_art) SD_LOG("MHXX panel art %s\n", path);
        }
        bottom_hud_set_mhxx_art(mhxx_art != NULL);
    }
    if (!mhxx_art) return NULL;
    if (!ov || ow != w || oh != h || gen != bottom_hud_layout_gen()) {
        free(ov);
        ov = malloc((size_t)w * h * 4), ow = w, oh = h, gen = bottom_hud_layout_gen();
        if (ov) bottom_hud_mhxx_picture(ov, w, h, mhxx_art, MHXX_ART_W);
    }
    return ov;
}

// ---- the title screen's prompt: MHXX's PRESS (A) BUTTON (panels/mhxx-press.bmp, cut from the player's own MHXX) on the
// bottom screen while the title shows, in place of MHGU's on the top one (bottom_hud_title)
static uint32_t *press_px;
static int press_w, press_h;
static void load_press(void) {
    static bool tried;
    if (tried) return;
    tried = true;
    char path[320], cwd[256];
    if (!getcwd(cwd, sizeof cwd)) cwd[0] = 0;
    snprintf(path, sizeof path, "%s%spanels/mhxx-press.bmp", cwd, cwd[0] ? "/" : "");
    SDL_Surface *bmp = SDL_LoadBMP(path);
    SDL_Surface *img = bmp ? SDL_ConvertSurface(bmp, SDL_PIXELFORMAT_RGBA32) : NULL;
    if (bmp) SDL_DestroySurface(bmp);
    if (img && (press_px = malloc((size_t)img->w * img->h * 4))) {
        press_w = img->w, press_h = img->h;
        for (int y = 0; y < press_h; y++)
            memcpy(press_px + y * press_w, (const uint8_t *)img->pixels + (size_t)img->pitch * y, (size_t)press_w * 4);
        SD_LOG("title prompt %s %dx%d\n", path, press_w, press_h);
    } else SD_LOG("no title prompt (%s): MHGU's stays on the top screen\n", path);
    if (img) SDL_DestroySurface(img);
    bottom_hud_set_press_art(press_px != NULL);
}
// Over the picture (w x h, opaque): as wide as on the 3DS bottom screen (264 of its 320 pixels) whatever the file's
// size (one made larger, upscaled, stays as sharp as it is), centred, smoothed, by its alpha.
static void draw_press(uint32_t *frame, uint32_t w, uint32_t h) {
    float dw = 264.0f * fminf((float)w / 320.0f, (float)h / 240.0f), s = dw / (float)press_w;
    float dh = (float)press_h * s, x0 = ((float)w - dw) * 0.5f, y0 = ((float)h - dh) * 0.5f;
    for (int v = (int)y0; v < (int)(y0 + dh) && v < (int)h; v++)
        for (int u = (int)x0; u < (int)(x0 + dw) && u < (int)w; u++) {
            if (u < 0 || v < 0) continue;
            float fx = ((float)u + 0.5f - x0) / s - 0.5f, fy = ((float)v + 0.5f - y0) / s - 0.5f;
            int ix = (int)floorf(fx), iy = (int)floorf(fy);
            float tx = fx - (float)ix, ty = fy - (float)iy, acc[4] = {0};
            for (int k = 0; k < 4; k++) {
                int sx = ix + (k & 1), sy = iy + (k >> 1);
                if (sx < 0) sx = 0;
                if (sy < 0) sy = 0;
                if (sx >= press_w) sx = press_w - 1;
                if (sy >= press_h) sy = press_h - 1;
                uint32_t c = press_px[sy * press_w + sx];
                float wgt = ((k & 1) ? tx : 1.0f - tx) * ((k >> 1) ? ty : 1.0f - ty), a = (float)(c >> 24) / 255.0f * wgt;
                acc[0] += (float)(c & 0xff) * a, acc[1] += (float)(c >> 8 & 0xff) * a, acc[2] += (float)(c >> 16 & 0xff) * a, acc[3] += a;
            }
            if (acc[3] <= 0.0f) continue;
            uint32_t *d = &frame[v * w + u], o = *d;
            float a = acc[3];
            uint32_t r = (uint32_t)(acc[0] + (float)(o & 0xff) * (1.0f - a)), g = (uint32_t)(acc[1] + (float)(o >> 8 & 0xff) * (1.0f - a)),
                     b = (uint32_t)(acc[2] + (float)(o >> 16 & 0xff) * (1.0f - a));
            *d = 0xff000000u | (b > 255 ? 255 : b) << 16 | (g > 255 ? 255 : g) << 8 | (r > 255 ? 255 : r);
        }
}

static bool near_colour(uint32_t a, uint32_t b) {
    for (int i = 0; i < 24; i += 8) {
        int d = (int)(a >> i & 0xff) - (int)(b >> i & 0xff);
        if (d < -3 || d > 3) return false;
    }
    return true;
}

// ---- the picture
typedef struct {
    uint32_t *frame, w, h, stride;  // (stride: the frame's row length in pixels, w or a window buffer's)
    const uint32_t *wallpaper;
    bool quest;  // (a quest picture: its panels kept, the wallpaper round them; else all wallpaper)
    bool done;  // (the frame was written: the picture was of the frame's size)
    const uint32_t *mhxx;  // (PanelBorders = MHXX: its board and frames, over a quest picture: mhxx_picture)
    uint32_t bg;  // (the GPU background the wallpaper and board are in, 0 none: gpu_background)
} Copy;

// Which pixels of a w x h picture are on a placed panel (bottom_hud_covers), worked out once per size and placement:
// asked per pixel each frame, the screen fit and the panel list were redone 1.3 million times a frame on the Thor.
static const uint8_t *covered(uint32_t w, uint32_t h) {
    static uint8_t *mask;
    static uint32_t mw, mh, gen;
    if (!mask || mw != w || mh != h || gen != bottom_hud_layout_gen()) {
        free(mask);
        mask = malloc((size_t)w * h), mw = w, mh = h, gen = bottom_hud_layout_gen();
        if (!mask) return NULL;
        for (uint32_t v = 0; v < h; v++)
            for (uint32_t u = 0; u < w; u++) mask[v * w + u] = bottom_hud_covers(u, v, w, h);
    }
    return mask;
}

// The wallpaper and MHXX's board and frames for the GPU to lay (bottom_hud_set_background), made again when one of them,
// the panels or their colours change: then a quest picture comes with them in it, and is only copied (hud_copy laid them
// pixel by pixel, 5 ms a picture on the Thor), made again for each new wallpaper picture (a scene's, each step of a fade).
// MHGU_BOTTOM_GPU_BG=0 (env.txt): never, as before. Returns the background's number, 0 none.
static uint32_t gpu_background(uint32_t w, uint32_t h, const uint32_t *wp, bool changed, const uint32_t *ov) {
    static int env = -1;
    static uint32_t gen, kw, kh, klayout, kpad, kart;
    static const uint32_t *kwp, *kov;
    static int kbg = -1;
    if (env < 0) {
        const char *e = getenv("MHGU_BOTTOM_GPU_BG");
        env = !(e && atoi(e) == 0);
        if (!env) SD_LOG("the panels' background stays on the panel thread (MHGU_BOTTOM_GPU_BG=0)\n");
    }
    uint32_t pad = 0, art = 0;
    bottom_hud_fills(&pad, &art);
    bool want = env && (wp || ov);
    if (!want) {
        if (gen) bottom_hud_set_background(NULL, NULL, NULL, 0, w, h, false), gen = 0, kwp = kov = NULL, kw = 0;
        return 0;
    }
    bool panels_same = gen && w == kw && h == kh && ov == kov && klayout == bottom_hud_layout_gen() && pad == kpad && art == kart &&
                       kbg == g_config.bottom_background;
    if (panels_same && wp == kwp && !changed) return gen;
    kw = w, kh = h, kwp = wp, kov = ov, klayout = bottom_hud_layout_gen(), kpad = pad, kart = art, kbg = g_config.bottom_background;
    size_t n = (size_t)w * h;
    uint32_t *under = malloc(n * 4), *over = malloc(n * 4);
    int cap = 512, nr = 0;
    int32_t (*r)[4] = malloc((size_t)cap * sizeof *r);
    const uint8_t *cov = wp ? covered(w, h) : NULL;
    if (!under || !over || !r || (wp && !cov)) {
        free(under), free(over), free(r);
        if (gen) bottom_hud_set_background(NULL, NULL, NULL, 0, w, h, false);
        return gen = 0;
    }
    bottom_hud_empty_picture(under, w, h, true);
    int prev0 = 0, prev1 = 0;  // (the rectangles that reach the row before: r[prev0 .. prev1))
    for (uint32_t v = 0; v < h; v++) {
        int cur0 = nr;
        uint32_t run = UINT32_MAX;
        for (uint32_t u = 0; u <= w; u++) {
            bool m = false;
            if (u < w) {
                size_t i = (size_t)v * w + u;
                uint32_t p = under[i], o = 0;
                if (wp && !cov[i]) p = wp[i], o = p, m = true;
                if (ov) {
                    uint32_t x = ov[i], k = x & 0xff000000u;
                    if (k == MHXX_ALWAYS) p = o = x, m = true;
                    else if ((k == MHXX_ON_FILL && near_colour(p, pad)) || (k == MHXX_ON_ART_FILL && near_colour(p, art))) p = x;
                }
                under[i] = 0xff000000u | p, over[i] = 0xff000000u | o;
            }
            if (m && run == UINT32_MAX) run = u;
            if (!m && run != UINT32_MAX) {  // (a run run .. u: the rectangle above it taken down a row, or a new one)
                int j = prev0;
                while (j < prev1 && !(r[j][0] == (int32_t)run && r[j][2] == (int32_t)u && r[j][3] == (int32_t)v)) j++;
                if (j < prev1) {
                    r[j][3] = (int32_t)v + 1;
                    int32_t t[4];  // (kept among this row's: swapped to the end)
                    memcpy(t, r[j], sizeof t);
                    if (nr == cap) {
                        void *g = realloc(r, (size_t)(cap *= 2) * sizeof *r);
                        if (!g) { free(under), free(over), free(r); return gen = 0; }
                        r = g;
                    }
                    memcpy(r[nr++], t, sizeof t);
                    r[j][2] = r[j][0];  // (the old one emptied: x1 = x0, skipped by the blit)
                } else {
                    if (nr == cap) {
                        void *g = realloc(r, (size_t)(cap *= 2) * sizeof *r);
                        if (!g) { free(under), free(over), free(r); return gen = 0; }
                        r = g;
                    }
                    r[nr][0] = (int32_t)run, r[nr][1] = (int32_t)v, r[nr][2] = (int32_t)u, r[nr][3] = (int32_t)v + 1, nr++;
                }
                run = UINT32_MAX;
            }
        }
        prev0 = cur0, prev1 = nr;
    }
    int k = 0;  // (the emptied ones out)
    for (int i = 0; i < nr; i++)
        if (r[i][2] > r[i][0]) memmove(r[k++], r[i], sizeof r[i]);
    gen = bottom_hud_set_background(under, over, r, k, w, h, panels_same);
    if (!panels_same) SD_LOG("panels' background for the GPU: %ux%u, %d rectangles over\n", w, h, k);
    return gen;
}

// The game's bottom picture (RGBA8, w x h: bottom_hud.c) into the frame, opaque, with the wallpaper round the panels.
static void hud_copy(const uint32_t *rgba, uint32_t w, uint32_t h, void *ctx) {
    Copy *c = ctx;
    if (w != c->w || h != c->h) return;  // (made before the panel's last resize: the next one fits)
    c->done = true;
    const uint8_t *cov = c->wallpaper && c->quest ? covered(w, h) : NULL;
    if ((!c->wallpaper && !(c->quest && c->mhxx)) || (c->quest && c->bg && bottom_hud_taken_bg() == c->bg)) {
        // (nothing to lay over it, or the GPU laid it: the picture as it is)
        for (uint32_t v = 0; v < h; v++) {
            uint32_t *d = c->frame + (size_t)v * c->stride;
            const uint32_t *s = rgba + (size_t)v * w;
            for (uint32_t u = 0; u < w; u++) d[u] = 0xff000000u | s[u];
        }
        return;
    }
    const uint32_t *ov = c->quest ? c->mhxx : NULL;
    uint32_t pad = 0, art = 0;
    if (ov) bottom_hud_fills(&pad, &art);
    for (uint32_t v = 0; v < h; v++)
        for (uint32_t u = 0; u < w; u++) {
            uint32_t p = rgba[v * w + u];
            if (c->wallpaper && (!c->quest || !(cov ? cov[v * w + u] : bottom_hud_covers(u, v, w, h)))) p = c->wallpaper[v * w + u];
            if (ov) {  // (the board everywhere on the grid; a frame only where the game left the box's fill)
                uint32_t o = ov[v * w + u], k = o & 0xff000000u;
                if (k == MHXX_ALWAYS || (k == MHXX_ON_FILL && near_colour(p, pad)) || (k == MHXX_ON_ART_FILL && near_colour(p, art)))
                    p = o;
            }
            c->frame[(size_t)v * c->stride + u] = 0xff000000u | p;
        }
}

static bool compose(uint32_t *frame, uint32_t stride, uint32_t w, uint32_t h, SecondDisplayState *st, bool hud_only) {
    bool had_hud = st->hud_seq != 0, changed;
    Copy c = {frame, w, h, stride, second_display_wallpaper(w, h, &changed), true, false, mhxx_picture(w, h)};
    if (changed) st->empty_shown = false;
    c.bg = gpu_background(w, h, c.wallpaper, changed, c.mhxx);
    load_press();
    static bool title_shown;
    bool title = press_px && bottom_hud_title();
    if (title != title_shown) st->empty_shown = false;  // (the prompt comes or goes: the background picture again)
    if (bottom_hud_take(hud_copy, &c, &st->hud_seq) && c.done) {
        if (!had_hud) SD_LOG("showing the game's bottom picture\n");
        st->empty_shown = false;
        return true;
    }
    if (hud_only) return false;
    // (nothing new from the game: the panel keeps its picture, until no panel piece has been drawn for a while)
    if (st->empty_shown || (had_hud && !bottom_hud_stale())) return false;
    uint32_t *empty = malloc((size_t)w * h * 4);
    if (!empty) return false;
    bottom_hud_empty_picture(empty, w, h, false);  // (out of a quest: the background alone)
    c.quest = false;
    hud_copy(empty, w, h, &c);
    free(empty);
    if (title) draw_press(frame, w, h);  // (the title screen: MHXX's prompt over it)
    title_shown = title;
    st->empty_shown = true;
    return true;
}

bool second_display_compose(uint32_t *frame, uint32_t w, uint32_t h, SecondDisplayState *st) {
    return compose(frame, w, w, h, st, false);
}
bool second_display_compose_hud(uint32_t *dst, uint32_t stride, uint32_t w, uint32_t h, SecondDisplayState *st) {
    return compose(dst, stride, w, h, st, true);
}

void second_display_apply(void) {
    config_second_display_request();
#ifdef __ANDROID__
    second_display_kick();  // (its options: the picture again)
#endif
}
#endif
