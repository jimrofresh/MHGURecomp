// From cerroverb's MHGURecomp-aarch64 fork (89c29ab, MIT like the rest of this repo), where a DRM lease puts it on a
// dual-screen handheld's panel under Linux; here the panel is Android's (second_display_android.c).
//
// The second display's picture, made from the game's own HUD. The pieces of a few HUD groups (bottom_hud_group) are
// drawn a second time, as the game drew them, into an image of the panel's size: the same pipelines, descriptor sets
// and buffers, only the viewport and scissor move them to their place on the panel. They leave the top screen, as on
// MHXX.
// That image is copied to host memory in the same submission; the panel thread (second_display.c) takes the newest copy
// the GPU has finished. Nothing on the game's side waits: the extra draws and the copy go into the command buffer the
// frame records anyway, and a slot the panel is reading is skipped.
//   MHGU_BOTTOM_HUD_TEST=<w>x<h>   (test) make the bottom image without a panel, saved as shots/bottom_<n>.png every 2 s
#include "../../config.h"  // (MHGU_DUAL_SCREEN)
#ifdef MHGU_DUAL_SCREEN
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <math.h>
#include <time.h>

#include "vk.h"
#include "bottom_hud.h"
#include "../../rt.h"
#include "../../hle/input.h"
#include "../../hle/itembar.h"
#include "../../mods.h"  // (villagehub_counter_open)
#include "second_display.h"

volatile bool g_bottom_hud_on;
extern volatile int g_hudtrace_active;  // (exec.c)

// ---- the MHXX bottom screen: its 320x240 picture, its panel grid centred on the panel at the largest fit (screen_fit:
// its shape kept; the background, colour or wallpaper, fills the rest), with MHXX's panel base: a grid of 4 x 3
// cells under the top bar (cell edges measured on MHXX's quest screen, test/mhxx-reference, Azahar 2126.2). [Dual Screen] Panels places panels on it, as MHXX's Panel Customize does.
// A panel taller than MHXX's grid gets more rows of the same height below its three (grid_rows): as many as fit while the
// panels stay at least ROWS_MIN_SCALE of the size they have with three. The AYN Thor's bottom screen (1240x1080 upright)
// gets 4, the panels 2% smaller; a portrait one (1080x1240) 5 at full size; 4:3 and wider screens keep MHXX's 3.
#define MAX_ROWS 6
static const int16_t cell_x_3ds[5] = {2, 81, 161, 240, 319};
// (the columns as placed: MHXX's, or on a custom layout widened to the panel's width where it is wider than the grid's
// shape (screen_fit), each side by whole units, the columns spread evenly)
static int16_t cell_x[5] = {2, 81, 161, 240, 319};
static const int16_t cell_y[MAX_ROWS + 1] = {26, 97, 168, 237, 308, 379, 450};

// A part of the game's 1280x720 HUD canvas: its pieces, by layer and place (hudtrace in a quest, 2026-11-20).
typedef struct { float z, x0, y0, x1, y1; } Source;
#define ARTS_ROW(i) {100.0f, 640.0f, 560.0f + 50.0f * (i), 980.0f, 610.0f + 50.0f * (i) + ((i) == 2 ? 5.0f : 0.0f)}
// The panels: name, size in cells, MHXX's dark (Hunter Arts) or light frame, and the canvas parts drawn in them. With
// three parts the panel is split in three, down (arts3v) or across (arts3h).
typedef struct { const char *name; uint8_t cols, rows; bool dark, across; uint8_t nsrc; Source src[3]; } Kind;
// The custom panels (K_ARTS3C on): the AYN Thor layout made for this build (2026-12-18). Only a layout with one of them
// gets the extra rows, the panels kept through area changes, the Hunter Arts boxes following the arts equipped and the
// other changes of this build; the stock panels, and a layout of only those, work as upstream's.
enum { K_ARTS3V, K_ARTS3H, K_MAP, K_ITEMBAR, K_STATUS, K_PALICO, K_TARGET, K_DPAD,
       K_ARTS3C, K_PALICO2, K_STATUS2, K_MAP2, K_ITEMBAR2, K_TARGET2, NKINDS };
#define CUSTOM(k) ((k) >= K_ARTS3C)
static const Kind kinds[NKINDS] = {
    [K_ARTS3V] = {"arts3v", 2, 3, true, false, 3, {ARTS_ROW(0), ARTS_ROW(1), ARTS_ROW(2)}},
    [K_ARTS3H] = {"arts3h", 4, 1, true, true, 3, {ARTS_ROW(0), ARTS_ROW(1), ARTS_ROW(2)}},
    // (the pieces of all of the minimap's views; the panel fits the map picture's outline, find_map, else this frame:
    // the zone view's place)
    [K_MAP] = {"map", 2, 2, false, false, 1, {{105.0f, 900.0f, 60.0f, 1280.0f, 360.0f}}},
    [K_ITEMBAR] = {"itembar", 2, 1, false, false, 1, {{103.0f, 980.0f, 560.0f, 1280.0f, 720.0f}}},
    [K_STATUS] = {"status", 4, 1, false, false, 1, {{103.0f, 0.0f, 0.0f, 760.0f, 95.0f}}},
    [K_PALICO] = {"palico", 4, 1, false, false, 1, {{103.0f, 0.0f, 95.0f, 760.0f, 200.0f}}},
    [K_TARGET] = {"target", 2, 1, false, false, 1, {{100.0f, 1150.0f, 20.0f, 1260.0f, 100.0f}}},
    [K_DPAD] = {"dpad", 2, 2, false, false, 0, {{0}}},
    // ---- custom
    // (compact: the three Hunter Arts stacked in 2x1 in one light frame, each as the game lays it out, its button left of
    // its gauge)
    [K_ARTS3C] = {"arts3c", 2, 1, false, false, 3, {ARTS_ROW(0), ARTS_ROW(1), ARTS_ROW(2)}},
    // (the party list in 2x1: measured x 16..218, y 105..246 for the hunter and two Palicoes, rows 45 apart. Sized for
    // those three rows: a fourth (an online party) stays on the top screen)
    [K_PALICO2] = {"palico2", 2, 1, false, false, 2, {{103.0f, 6.0f, 98.0f, 228.0f, 254.0f}, {103.0f, 229.0f, 98.0f, 300.0f, 254.0f}}},
    // (the clock, bars and gauges in two rows: status_layout. Measured in quests: the pieces span x 10..766, y 11..103;
    // down to 104 only, the party list's hunter row starting at about 105. The bars start at x 102 and gain 6.4 units a
    // point: health 100 ends (with its end piece) at 766, a maxed (150) stamina bar at 1086 (1620 of 1920 pixels on the
    // main screen). To 1090: a maxed bar reaches the panel's end)
    [K_STATUS2] = {"status2", 4, 1, false, false, 1, {{103.0f, 0.0f, 0.0f, 1090.0f, 104.0f}}},
    // (with a margin round the map, MAP_MARGIN)
    [K_MAP2] = {"map2", 2, 2, false, false, 1, {{105.0f, 900.0f, 60.0f, 1280.0f, 360.0f}}},
    // (measured: the pieces span x 993..1241, y 577..705; centred on them)
    [K_ITEMBAR2] = {"itembar2", 2, 1, false, false, 1, {{103.0f, 980.0f, 565.0f, 1254.0f, 717.0f}}},
    // (measured: the pieces span x 1174..1226, y 16..98; centred on them, with a margin)
    [K_TARGET2] = {"target2", 2, 1, false, false, 1, {{100.0f, 1150.0f, 8.0f, 1250.0f, 106.0f}}},
};
// The stock panel a custom one works as (touch, the minimap's outline).
static int base_kind(int k) {
    switch (k) {
    case K_PALICO2: return K_PALICO;
    case K_STATUS2: return K_STATUS;
    case K_MAP2: return K_MAP;
    case K_ITEMBAR2: return K_ITEMBAR;
    case K_TARGET2: return K_TARGET;
    default: return k;
    }
}

// The panels placed, from [Dual Screen] Panels ("name@column,row ..."), read once at the first HUD piece. A panel
// that overlaps one placed before it replaces it, as on MHXX.
#define MAX_PLACED 12
typedef struct { uint8_t kind, col, row; } Placed;
static Placed placed[MAX_PLACED];
static int nplaced = -1;
static char placed_from[sizeof g_config.bottom_panels];  // (the list they come from: a change in the settings menu applies
                                                         // at the next HUD pass)

static bool overlaps(const Placed *a, const Placed *b) {
    const Kind *ka = &kinds[a->kind], *kb = &kinds[b->kind];
    return a->col < b->col + kb->cols && b->col < a->col + ka->cols && a->row < b->row + kb->rows && b->row < a->row + ka->rows;
}

static uint64_t panel_frame[MAX_PLACED];  // (the frame each placed panel was last redrawn in: bottom_hud_flush)
static bool panels_new;  // (placed again: the picture starts over)
static bool custom_layout;  // (a custom panel placed: CUSTOM)
static _Atomic unsigned layout_gen;  // (counts placements: the panel thread's MHXX picture follows it)
static void place_panels(const char *list) {
    nplaced = 0;
    panels_new = true;
    atomic_fetch_add(&layout_gen, 1);
    snprintf(placed_from, sizeof placed_from, "%s", g_config.bottom_panels);
    char buf[256];
    snprintf(buf, sizeof buf, "%s", list);
    for (char *save = NULL, *tok = strtok_r(buf, " \t", &save); tok; tok = strtok_r(NULL, " \t", &save)) {
        char name[16];
        int col, row, k;
        if (sscanf(tok, "%15[a-z0-9]@%d,%d", name, &col, &row) != 3) { LOG("[bottom-hud] panel '%s': not name@column,row\n", tok); continue; }
        for (k = 0; k < NKINDS && strcmp(name, kinds[k].name); k++) {}
        if (k == NKINDS) { LOG("[bottom-hud] panel '%s': no such panel\n", name); continue; }
        if (col < 0 || row < 0 || col + kinds[k].cols > 4 || row + kinds[k].rows > MAX_ROWS) { LOG("[bottom-hud] panel '%s' does not fit at %d,%d\n", name, col, row); continue; }
        Placed p = {(uint8_t)k, (uint8_t)col, (uint8_t)row};
        int kept = 0;
        for (int i = 0; i < nplaced; i++) if (!overlaps(&placed[i], &p)) placed[kept++] = placed[i];
        nplaced = kept;
        if (nplaced < MAX_PLACED) placed[nplaced++] = p;
    }
    custom_layout = false;
    for (int i = 0; i < nplaced; i++) custom_layout |= CUSTOM(placed[i].kind);
    LOG("[bottom-hud] %d panels from \"%s\"%s\n", nplaced, list, custom_layout ? " (custom)" : "");
}

// The Hunter Arts the game draws, per placed panel: bit i for art row i (1, 2 or 3 equipped). Set by the render thread
// from each pass that drew art pieces (bottom_hud_flush), read by the touch thread; all three until the first is seen.
static _Atomic uint8_t art_mask[MAX_PLACED] = {7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7};
static int art_count(int p) {
    if (kinds[placed[p].kind].nsrc != 3) return 1;
    if (!CUSTOM(placed[p].kind)) return 3;  // (a stock arts panel: its three boxes always)
    int m = atomic_load(&art_mask[p]);
    return (m & 1) + (m >> 1 & 1) + (m >> 2 & 1);
}
// Art row sub's place among the equipped ones (0 for one not drawn), and the art row at place i.
static int art_place(int p, int sub) {
    if (!CUSTOM(placed[p].kind)) return sub;
    int m = atomic_load(&art_mask[p]), i = 0;
    for (int b = 0; b < sub; b++) i += m >> b & 1;
    return i;
}
static int art_row(int p, int i) {
    if (!CUSTOM(placed[p].kind)) return i;
    int m = atomic_load(&art_mask[p]);
    for (int b = 0; b < 3; b++)
        if (m >> b & 1 && i-- == 0) return b;
    return 0;
}

// Place i of n of a placed panel (its parts split evenly: the Hunter Arts equipped), in 3DS bottom screen pixels.
static void place_rect(int p, int i, int n, float r[4]) {
    const Kind *k = &kinds[placed[p].kind];
    float x0 = cell_x[placed[p].col], x1 = cell_x[placed[p].col + k->cols], y0 = cell_y[placed[p].row], y1 = cell_y[placed[p].row + k->rows];
    if (k->nsrc == 3 && k->across) {
        float w = (x1 - x0) / (float)n;
        x0 += w * (float)i, x1 = x0 + w;
    } else if (k->nsrc == 3) {
        float h = (y1 - y0) / (float)n;
        y0 += h * (float)i, y1 = y0 + h;
    }
    r[0] = x0, r[1] = y0, r[2] = x1, r[3] = y1;
}
// A placed panel's part (sub 0..2: an art row), in 3DS bottom screen pixels: its place among the arts equipped.
static void part_rect(int p, int sub, float r[4]) { place_rect(p, art_place(p, sub), art_count(p), r); }

// The framed boxes of a placed panel: one per part, as MHXX frames each Hunter Art on its own, else the whole panel.
// Box i of the count returned, in 3DS bottom screen pixels.
static int panel_boxes(int p) { return placed[p].kind == K_ARTS3C ? 1 : art_count(p); }  // (compact: one frame round all)
static void box_rect(int p, int i, float r[4]) {
    const Kind *k = &kinds[placed[p].kind];
    place_rect(p, i, panel_boxes(p), r);
    if (k->nsrc != 3) r[2] = cell_x[placed[p].col + k->cols], r[3] = cell_y[placed[p].row + k->rows];
}

// The 3DS picture on the panel: scale and top left (of the whole 320x240), from the upright size. What is fitted is the
// panel grid with a 2-pixel border all round it (x 0..320, y 24..238: the boxes as drawn are 2..318 x 26..236), not the
// whole 3DS screen, whose empty top bar would only be a strip of background above the grid: the grid takes the panel's
// full width or height, its shape kept, and the background fills the rest on the other two sides.
#define FIT_Y0 24.0f
#define FIT_W 320.0f
static float fit_h(int rows) { return (float)cell_y[rows] + 1.0f - FIT_Y0; }  // (3 rows: 214, MHXX's grid)
// The grid's rows on a w x h picture: MHXX's 3, or more while the grid at the picture's full width still fits its height.
#define ROWS_MIN_SCALE 0.9f
static float rows_scale(int rows, uint32_t w, uint32_t h) {
    return fminf((float)w / FIT_W, (float)h / fit_h(rows));
}
static int grid_rows(uint32_t w, uint32_t h) {
    if (!w || !h || !custom_layout) return 3;  // (a stock layout: MHXX's grid, as upstream)
    float s3 = rows_scale(3, w, h);
    for (int n = MAX_ROWS; n > 3; n--)
        if (rows_scale(n, w, h) >= ROWS_MIN_SCALE * s3) return n;
    return 3;
}
static void screen_fit(uint32_t w, uint32_t h, float *scale, float *x0, float *y0) {
    float fh = fit_h(grid_rows(w, h));
    float s = (float)w / FIT_W < (float)h / fh ? (float)w / FIT_W : (float)h / fh;
    *scale = s, *x0 = ((float)w - FIT_W * s) * 0.5f, *y0 = ((float)h - fh * s) * 0.5f - FIT_Y0 * s;
    // (a custom layout on a panel wider than the grid's shape (the Thor's: about 7 units over): the outer columns out by
    // the whole units that fit each side, so the panels reach the sides as they reach the top and bottom, not a strip of
    // background there)
    int e = custom_layout && w && h ? (int)floorf(((float)w / s - FIT_W) * 0.5f) : 0;
    if (e < 0) e = 0;
    for (int i = 0; i < 5; i++)
        cell_x[i] = (int16_t)(cell_x_3ds[i] - e + lroundf(2.0f * (float)e * (float)(cell_x_3ds[i] - cell_x_3ds[0]) / (float)(cell_x_3ds[4] - cell_x_3ds[0])));
}
// Is placed panel p on a w x h picture's grid? One placed in a row past its last stays off the bottom screen, and its
// pieces on the top one (a layout made for a tall panel, on a screen with MHXX's three rows).
static bool shown(int p, uint32_t w, uint32_t h) { return placed[p].row + kinds[placed[p].kind].rows <= grid_rows(w, h); }

// In a quest: the quest clock (layer 103, its pieces at the top left) was drawn this frame or the last. The panels
// take pieces only then; in town the same layers and places hold other windows, which stay on the top screen.
static uint64_t clock_frame;
static bool in_quest(float z, float x, float y) {
    if (z > 102.5f && z < 103.5f && x < 60.0f && y < 70.0f) clock_frame = g_present_count;
    return clock_frame + 1 >= g_present_count && clock_frame;
}

// The title screen: its picture (layer 108, the whole screen) drawn this frame or the last, and under it MHGU's PRESS (A)
// (layer 100, two pieces at 650,653 and 650,671: measured with hudtrace, 2026-12-19). With MHXX's prompt loaded (the panel
// thread's bottom_hud_set_press_art) MHGU's stays off the top screen and the panel shows MHXX's (second_display.c).
static uint64_t title_bg_frame;
static _Atomic uint64_t title_frame;
static _Atomic bool press_art;
static _Atomic uint64_t loading_frame, results_frame;  // (the frames a loading screen / quest results were seen: note_scene)
void bottom_hud_set_press_art(bool loaded) { atomic_store(&press_art, loaded); }
bool bottom_hud_title(void) {
    uint64_t f = atomic_load(&title_frame), now = g_present_count;
    // (1.5 s since the prompt: through its blink; but only while the title's own picture is still drawn: after A, the
    // bottom screen kept the title that long after the top had moved on)
    return f && now <= f + 90 && title_bg_frame && now <= title_bg_frame + 2;
}
static bool title_prompt(float z, float x, float y) {
    if (z > 107.5f && z < 108.5f && fabsf(x - 640.0f) < 1.0f && fabsf(y - 360.0f) < 1.0f) title_bg_frame = g_present_count;
    if (!(z > 99.5f && z < 100.5f && fabsf(x - 650.0f) < 2.0f && (fabsf(y - 653.0f) < 2.0f || fabsf(y - 671.0f) < 2.0f)))
        return false;
    if (!title_bg_frame || title_bg_frame + 1 < g_present_count) return false;
    atomic_store(&title_frame, g_present_count);
    return true;
}

// The scene the game shows, for [Dual Screen] SceneWallpapers, by the HUD pieces that mark it (the same marks as exec.c's
// 16:10 rules): the title (title_prompt's picture), a loading screen (its scrolling backdrop: layer 110, two of its rows at
// y 168 / 433 / 570 in one frame), the quest results (the Time Left bar's ends: layer 99 at x 80 or 1180, y 643), a
// quest (its clock: in_quest), else the village, hall or a menu.
// The loading backdrop scrolls left, its rows together, in tiles 579 apart (measured: about 1.74 a frame). Where it is,
// for the bottom's loading picture to scroll with it (bottom_present.c): the leftmost tile of its top row each frame,
// the moves between frames added up (a tile leaving at the left wraps by 579). On the game's 1280 x 720.
#define LOADING_TILE 579.0f
static _Atomic float loading_scroll;
float bottom_hud_loading_scroll(void) { return atomic_load(&loading_scroll); }
static void track_loading(float x) {
    static uint64_t frame, last_frame;
    static float left, last;
    if (frame != g_present_count) {
        if (frame) {  // (the last frame's leftmost tile, now that all of its pieces are in)
            if (last_frame && frame - last_frame <= 3) {
                float d = left - last;
                d -= LOADING_TILE * roundf(d / LOADING_TILE);
                atomic_store(&loading_scroll, atomic_load(&loading_scroll) - d);
            }
            last = left, last_frame = frame;
        }
        frame = g_present_count, left = x;
    } else if (x < left) left = x;
}

static void note_scene(float z, float x, float y) {
    static unsigned rows;
    static uint64_t rows_frame;
    if (z > 109.5f && z < 110.5f) {
        unsigned row = fabsf(y - 168.0f) < 0.3f ? 1u : fabsf(y - 433.0f) < 0.3f ? 2u : fabsf(y - 570.0f) < 0.3f ? 4u : 0u;
        if (row == 1) track_loading(x);
        if (rows_frame != g_present_count) rows = 0, rows_frame = g_present_count;
        rows |= row;
        if (rows & (rows - 1)) {
            uint64_t last = atomic_exchange(&loading_frame, g_present_count);
            // (the loading scene ends at the first frame without the backdrop: one drawn without it in the middle of a
            // loading screen would flash the next scene's picture, so such a gap is logged)
            if (last && last + 1 < g_present_count && g_present_count <= last + 120)
                LOG("[bottom-hud] the loading backdrop was missing for %llu frames\n", (unsigned long long)(g_present_count - last - 1));
        }
    }
    if (z > 98.5f && z < 99.5f && fabsf(y - 643.0f) < 0.5f && (fabsf(x - 80.0f) < 0.5f || fabsf(x - 1180.0f) < 0.5f))
        atomic_store(&results_frame, g_present_count);
}
static int scene_of(void);
uint32_t bottom_hud_state_key(void) {
    return (uint32_t)scene_of() | (uint32_t)bottom_hud_title() << 4 | (uint32_t)bottom_hud_stale() << 5;
}
int bottom_hud_scene(void) {
    static int last = -1;
    int sc = scene_of();
    if (sc != last) {
        static const char *const names[SCENES] = {"title", "loading", "results", "quest", "village", "quest select", "start-up"};
        LOG("[bottom-hud] scene: %s (frame %llu)\n", names[sc], (unsigned long long)g_present_count);
        last = sc;
    }
    return sc;
}
static int scene_of(void) {
    uint64_t now = g_present_count;
    #define LATELY(f) ((f) && now <= (f) + 30)  // (half a second: a scene's marks drawn every frame it shows)
    // (gone at once: bottom_hud_title. Only once its prompt has shown: starting up, the game draws the title's picture
    // for a moment, then not for over a second, and the start-up picture was left for the title's and back)
    if (title_bg_frame && now <= title_bg_frame + 2 && atomic_load(&title_frame)) return SCENE_TITLE;
    uint64_t lf = atomic_load(&loading_frame);
    // (the loading screen while its backdrop was drawn this frame, or the last: the panel thread asks mid-frame. A hold
    // after it (10 frames, 30 before) kept the bottom screen on the loading picture after the top went to the village:
    // measured on video, the backdrop's last frame to the bottom's switch took a quarter second)
    if (lf && now <= lf + 1) return SCENE_LOADING;
    if (LATELY(atomic_load(&results_frame))) return SCENE_RESULTS;
    // (a quest until its clock has been gone as long as the panels keep their picture (bottom_hud_stale): moving between
    // areas the game leaves the clock out for a second or so, and the scene went to the village and back each time)
    if (clock_frame && now <= clock_frame + 300) return SCENE_QUEST;
    #undef LATELY
    if (villagehub_counter_open()) return SCENE_QUEST_SELECT;  // (the game's own Quest Counter menus, drawn: villagehub.c)
    // (start-up, until the title's prompt has shown: the warnings and logos have no marks of their own, and the title's
    // picture is drawn for a moment, then gone for over a second, before the title comes up for good. And after the
    // title, its menus until the game's first loading screen)
    uint64_t tf = atomic_load(&title_frame);
    if (!clock_frame && (!tf ? !lf : lf < tf)) return SCENE_STARTUP;
    return SCENE_VILLAGE;
}

// The Quest Counter's quest list (villagehub.c: state 5) and the chosen quest's details beside it on the main screen: a
// card at the left (layer 100, measured with hudtrace 2026-12-19: its pieces at x 0..640, y 120..530 of 1280 x 720; the
// list at the right is layer 97), and under it the help box ("Please select a Quest to accept.": layer 96, x 0..620,
// y 560..705). Both go to the bottom screen as the main screen stacks them, fitted to it over the quest board picture.
// Their group is past the placed panels' (panel * 3 + part), and has the pass to itself: bottom_hud_flush.
#define PREVIEW_GROUP (MAX_PLACED * 3)
static const Source preview_src = {100.0f, 14.0f, 112.0f, 652.0f, 540.0f};
static const Source help_src = {96.0f, 0.0f, 545.0f, 652.0f, 715.0f};
static const Source preview_all = {0.0f, 0.0f, 112.0f, 652.0f, 715.0f};  // (the two together: the bottom's fit)
// (each centred across the bottom screen: on the main screen they aren't on one line. Measured on the bottom screen,
// 2026-12-19: the card's pieces span x 22..642, the help box's 9..617)
static const float preview_mid[2] = {332.0f, 313.0f};
static _Atomic uint64_t preview_frame;  // (the last frame a card piece was drawn)
// A window over the list (X: Today's Target, measured 2026-12-19): after the card the game dims the screen (layer 100,
// a piece at 0,0, drawn only then) and draws the window over it (layer 100: a frame at x 310..970, y 132..588). Both
// go to the bottom screen too, the window fitted and centred there over the card and help box: the layer-100 pieces
// after the dim in a frame. Group PREVIEW_GROUP + 2.
static const Source window_src = {100.0f, 300.0f, 120.0f, 980.0f, 600.0f};
static uint64_t dim_frame;
static int preview_piece(float z, float x, float y) {  // (1 the card's, 2 the help box's, 3 the window's, 0 none)
    const Source *g = &preview_src, *h = &help_src;
    bool card = z > g->z - 0.5f && z < g->z + 0.5f, help = z > h->z - 0.5f && z < h->z + 0.5f;
    if (!card && !help) return 0;
    if (card && fabsf(x) < 0.5f && fabsf(y) < 0.5f && villagehub_counter_state() == 5) dim_frame = g_present_count;
    if (card && dim_frame == g_present_count) {
        atomic_store(&preview_frame, g_present_count);
        return 3;
    }
    if (card && !(x >= g->x0 && x <= g->x1 && y >= g->y0 && y <= g->y1)) return 0;
    if (help && !(x >= h->x0 && x <= h->x1 && y >= h->y0 && y <= h->y1)) return 0;
    // (the quest list's state, or its card and help box still drawn just after it: accepting a quest leaves the state
    // while they fade out, which had them back on the top screen for those frames, a flicker. Only while they are
    // drawn frame after frame, and for half a second at most)
    static uint64_t list_frame;
    uint64_t now = g_present_count;
    if (villagehub_counter_state() == 5) list_frame = now;
    else if (!list_frame || now > list_frame + 30 || atomic_load(&preview_frame) + 1 < now) return 0;
    atomic_store(&preview_frame, now);
    return card ? 1 : 2;
}

// A HUD piece's place on the bottom screen: placed panel * 3 + part, -1 (it stays on the top screen only), or BOTTOM_DROP
// (drawn on neither: MHGU's title prompt, MHXX's taking its place).
int bottom_hud_group(float z, float x, float y) {
    if (nplaced < 0) place_panels(g_config.bottom_panels[0] ? g_config.bottom_panels : BOTTOM_PANELS_DEFAULT);
    note_scene(z, x, y);
    if (title_prompt(z, x, y) && atomic_load(&press_art)) return BOTTOM_DROP;
    int pv = custom_layout ? preview_piece(z, x, y) : 0;
    if (pv) return PREVIEW_GROUP + pv - 1;
    if (!in_quest(z, x, y)) return -1;
    uint32_t pw, ph;
    bottom_hud_size(&pw, &ph);
    for (int p = 0; p < nplaced; p++) {
        if (!shown(p, pw, ph)) continue;
        const Kind *k = &kinds[placed[p].kind];
        for (int i = 0; i < k->nsrc; i++) {
            const Source *g = &k->src[i];
            if (z > g->z - 0.5f && z < g->z + 0.5f && x >= g->x0 && x <= g->x1 && y >= g->y0 && y <= g->y1) return p * 3 + i;
        }
    }
    // (measuring: a piece under the status area that no panel takes, once per place: the status effects' icons)
    if (custom_layout && z > 99.5f && z < 106.5f && x >= 200.0f && x <= 900.0f && y >= 60.0f && y <= 300.0f) {
        static struct { int x, y, z; } seen[64];
        static int nseen;
        int xi = (int)x / 4, yi = (int)y / 4, zi = (int)z;
        bool known = false;
        for (int i = 0; i < nseen && !known; i++) known = seen[i].x == xi && seen[i].y == yi && seen[i].z == zi;
        if (!known && nseen < 64) {
            seen[nseen++] = (typeof(seen[0])){xi, yi, zi};
            LOG("[bottom-hud] untaken piece at %.1f,%.1f layer %.1f\n", x, y, z);
        }
    }
    return -1;
}


// The last game frame that drew a panel piece: the panel shows the empty panels again a while after it (back in town)
static _Atomic uint64_t last_piece_frame;
static _Atomic bool preview_shown;  // (the HUD image holds the quest card, not the panels: bottom_hud_flush)
bool bottom_hud_stale(void) {
    uint64_t f = atomic_load(&last_piece_frame);
    // (the quest card: gone with it, at once, the wallpaper again; not the panels' 5 s hold)
    if (atomic_load(&preview_shown)) return g_present_count > atomic_load(&preview_frame) + 2;
    // (5 s at 60 fps: the panels keep their last picture through an area change or a short menu; back in town, or a
    // long menu, the empty panels again)
    // (a loading screen showing: its picture on the bottom screen, not the panels. Between areas the game draws the
    // quest's HUD under the loading backdrop, so the panels' pieces kept coming and their picture stayed up: the
    // bottom screen never showed the loading picture there (2026-12-19))
    uint64_t lf = atomic_load(&loading_frame);
    if (lf && g_present_count <= lf + 1) return true;
    if (f && lf > f) return true;  // (a loading screen since: the quest is over, its panels go)
    return f && g_present_count > f + (custom_layout ? 300 : 30);  // (a stock layout: half a second, as upstream)
}

// ---- the draws of the pass being recorded
#define MAX_DRAWS 256
static BottomDraw draws[MAX_DRAWS];
static int ndraws;

// A piece of a panel's group as big as no HUD part is (an effect drawn over the screen in strips: a bush's leaves, the
// food aura, an impact's dust) stays on the top screen: by its place alone it was taken, and the top screen showed
// gaps where its strips went (2026-12-18). Larger than its canvas part by half again and 40 units more, either way.
bool bottom_hud_accepts(int group, const float outline[4]) {
    if (outline[2] <= outline[0] || outline[3] <= outline[1]) return true;  // (unknown: by its place, as before)
    int p = group / 3, sub = group % 3;
    if (group >= PREVIEW_GROUP || p < 0 || p >= nplaced || !CUSTOM(placed[p].kind)) return true;
    const Source *g = &kinds[placed[p].kind].src[sub];
    float w = outline[2] - outline[0], h = outline[3] - outline[1];
    if (w <= (g->x1 - g->x0) * 1.5f + 40.0f && h <= (g->y1 - g->y0) * 1.5f + 40.0f) return true;
    static uint64_t told;
    if (g_present_count > told + 60) {
        told = g_present_count;
        LOG("[bottom-hud] a %.0fx%.0f piece at %.0f,%.0f (layer %.1f) left on the top screen: too big for %s\n", w, h,
            outline[0], outline[1], g->z, kinds[placed[p].kind].name);
    }
    return false;
}

bool bottom_hud_is_status(int group) {
    int p = group / 3;
    return p >= 0 && p < nplaced && placed[p].kind == K_STATUS2;
}

bool bottom_hud_unknown(int group, float z, float x, float y, int fmt, uint32_t count) {
    static int take = -1;
    if (take < 0) {
        const char *e = getenv("MHGU_BOTTOM_UNKNOWN");
        take = !(e && e[0] == '0');
        LOG("[bottom-hud] pieces of unknown outline: %s\n", take ? "taken by their place" : "left on the top screen");
    }
    int p = group / 3;
    static struct { int group, fmt; int x, y, z; } seen[256];
    static int nseen;
    int xi = (int)x, yi = (int)y, zi = (int)z;
    bool known = false;
    for (int i = 0; i < nseen && !known; i++)
        known = seen[i].group == group && seen[i].fmt == fmt && seen[i].x == xi && seen[i].y == yi && seen[i].z == zi;
    if (!known && nseen < 256) {
        seen[nseen++] = (typeof(seen[0])){group, fmt, xi, yi, zi};
        LOG("[bottom-hud] unknown outline: %s piece at %.1f,%.1f layer %.1f, vertex format %d, %u vertices%s\n",
            p >= 0 && p < nplaced ? kinds[placed[p].kind].name : "?", x, y, z, fmt, count, take ? "" : " (left on top)");
    }
    return take;
}

void bottom_hud_record(const BottomDraw *d) {
    if (ndraws < MAX_DRAWS) draws[ndraws++] = *d;
}
void bottom_hud_discard(void) { ndraws = 0; }

// ---- the bottom image: one image per attachment of the game's HUD pass (the pipelines need a pass of the same
// formats), and an RGBA8 image the colour is converted into for the copy
static _Atomic uint32_t want_w, want_h;
static uint32_t img_w, img_h;
static struct { VkFormat format; TexBackend b; VkImageView view; } att[9];
static uint32_t natt;
static TexBackend rgba;
static uint64_t cleared_frame = UINT64_MAX;

void bottom_hud_set_size(uint32_t w, uint32_t h) {
    atomic_store(&want_h, h);
    atomic_store(&want_w, w);
}
void bottom_hud_size(uint32_t *w, uint32_t *h) { *w = atomic_load(&want_w), *h = atomic_load(&want_h); }

static bool make_image(TexBackend *b, VkFormat f, VkImageAspectFlags aspect, VkImageUsageFlags usage) {
    VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = f,
                            .extent = {img_w, img_h, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                            .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = usage, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    memset(b, 0, sizeof *b);
    if (vmaCreateImage(g_vk.vma, &ci, &ai, &b->image, &b->mem, NULL) != VK_SUCCESS) return false;
    b->format = f, b->base_type = VK_IMAGE_VIEW_TYPE_2D, b->width = img_w, b->height = img_h;
    b->depth = b->layers = b->levels = b->samples = 1;
    b->aspect = aspect, b->gpu_owned = true;
    vk_image_init_layout(vk_upload_cmd(), b->image, aspect);
    return true;
}

static VkImageAspectFlags depth_aspect(VkFormat f) {
    return f == VK_FORMAT_D16_UNORM || f == VK_FORMAT_D32_SFLOAT || f == VK_FORMAT_X8_D24_UNORM_PACK32 ? VK_IMAGE_ASPECT_DEPTH_BIT
         : f == VK_FORMAT_S8_UINT ? VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
}

// The images of the last size, let go (after the submissions that use them: vk_defer_*). Their views too: the view
// cache knows them by the TexBackend's address, which the next image of that attachment has again.
static void free_images(void) {
    for (uint32_t i = 0; i < natt; i++) {
        vk_views_forget(&att[i].b);
        vk_defer_image(att[i].b.image, att[i].b.mem);
    }
    if (rgba.image) vk_views_forget(&rgba), vk_defer_image(rgba.image, rgba.mem);
    memset(att, 0, sizeof att), memset(&rgba, 0, sizeof rgba);
    natt = 0;
}

// The attachments for these formats at the panel's size, made again when the panel asks for another size (a window
// the player resizes: second_display_desktop.c); the HUD pass keeps its formats.
static bool need_full = true;  // (the picture to start over: draw_panels)
static bool ensure_images(const VkFormat *color, uint32_t ncolor, VkFormat depth) {
    VkFormat want[9];
    uint32_t n = 0;
    for (uint32_t i = 0; i < ncolor; i++) if (color[i] != VK_FORMAT_UNDEFINED) want[n++] = color[i];
    if (depth != VK_FORMAT_UNDEFINED) want[n++] = depth;
    bool formats = n == natt;
    for (uint32_t i = 0; formats && i < n; i++) formats = att[i].format == want[i];
    uint32_t w = atomic_load(&want_w), h = atomic_load(&want_h);
    if (formats && img_w == w && img_h == h) return true;
    if (natt && !formats) {
        static bool told;
        if (!told) told = true, LOG("[bottom-hud] a HUD pass of other formats: not drawn\n");
        return false;
    }
    free_images();
    img_w = w, img_h = h;
    static const VkComponentMapping id = {0};
    for (uint32_t i = 0; i < n; i++) {
        bool is_depth = depth != VK_FORMAT_UNDEFINED && i == n - 1;
        VkImageAspectFlags a = is_depth ? depth_aspect(want[i]) : VK_IMAGE_ASPECT_COLOR_BIT;
        VkImageUsageFlags u = is_depth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT
                                       : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        if (!make_image(&att[i].b, want[i], a, u)) {
            LOG("[bottom-hud] could not make a %ux%u image\n", img_w, img_h);
            natt = i, free_images(), img_w = img_h = 0;
            return false;
        }
        att[i].format = want[i];
        att[i].view = vk_image_view(&att[i].b, VK_IMAGE_VIEW_TYPE_2D, want[i], 0, 1, 0, 1, id, a);
    }
    natt = n;
    if (!make_image(&rgba, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT,
                    VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT)) {
        free_images(), img_w = img_h = 0;
        return false;
    }
    LOG("[bottom-hud] %ux%u, %u attachments, colour format %d\n", img_w, img_h, n, att[0].format);
    need_full = true;
    return true;
}

// ---- host copies: the panel reads one slot while the game fills another
#define SLOTS 3
#define PENDING UINT64_MAX
static struct { VkBuffer buf; VmaAllocation mem; uint32_t *px, w, h; _Atomic uint64_t seq; uint32_t bg; } slot[SLOTS];
static uint32_t bg_gen;  // (render thread: the GPU background in the image now, 0 none: copy_out marks each slot with it)
static bool bg_live;  // (render thread: bg_under / bg_over hold a background of the image's size: bottom_hud_flush)
static uint64_t flush_frame;  // (render thread: the frame the HUD image was last drawn)
static _Atomic uint32_t taken_bg;
static _Atomic int reading = -1;
static int last_slot;

// The slots of another size let go: each marked pending first (the panel then never starts on it, see take_slot),
// waited for while the panel is still copying out of it (a copy of one picture: a millisecond or so), then freed after
// the submissions that write it.
static void free_slots(void) {
    for (int i = 0; i < SLOTS; i++) {
        if (!slot[i].px) continue;
        atomic_store(&slot[i].seq, PENDING);
        while (atomic_load(&reading) == i) sched_yield();
        vk_defer_buffer(slot[i].buf, slot[i].mem);
        slot[i].buf = VK_NULL_HANDLE, slot[i].mem = NULL, slot[i].px = NULL, slot[i].w = slot[i].h = 0;
    }
}

static bool ensure_slots(void) {
    if (slot[SLOTS - 1].px && slot[0].w == img_w && slot[0].h == img_h) return true;
    free_slots();
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = (VkDeviceSize)img_w * img_h * 4,
                             .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO,
                                  .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
    for (int i = 0; i < SLOTS; i++) {
        VmaAllocationInfo info;
        if (vmaCreateBuffer(g_vk.vma, &bi, &ai, &slot[i].buf, &slot[i].mem, &info) != VK_SUCCESS) {
            LOG("[bottom-hud] no host memory for the copies\n");
            slot[i].buf = VK_NULL_HANDLE, slot[i].mem = NULL;
            free_slots();
            return false;
        }
        slot[i].px = info.pMappedData, slot[i].w = img_w, slot[i].h = img_h;
        atomic_store(&slot[i].seq, 0);  // (after its size: the panel reads those once it sees a number here)
    }
    return true;
}

// A slot the panel isn't reading, marked pending before the check (the panel marks reading before it checks the seq:
// one of the two sees the other).
static int take_slot(void) {
    for (int k = 1; k <= SLOTS; k++) {
        int i = (last_slot + k) % SLOTS;
        uint64_t old = atomic_exchange(&slot[i].seq, PENDING);
        if (atomic_load(&reading) != i) return last_slot = i;
        atomic_store(&slot[i].seq, old);
    }
    return -1;
}

static void host_read_barrier(VkCommandBuffer cb) {
    VkMemoryBarrier b = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                         .dstAccessMask = VK_ACCESS_HOST_READ_BIT};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &b, 0, NULL, 0, NULL);
}

// Colour attachment 0 as RGBA8 into a free slot, which then carries this submission's number.
static void copy_out(VkCommandBuffer cb, uint64_t seq) {
    int i = take_slot();
    if (i < 0) return;
    VkImage src = att[0].b.image;
    if (att[0].format != VK_FORMAT_R8G8B8A8_UNORM) {
        VkImageBlit bl = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .srcOffsets = {{0, 0, 0}, {(int32_t)img_w, (int32_t)img_h, 1}},
                          .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstOffsets = {{0, 0, 0}, {(int32_t)img_w, (int32_t)img_h, 1}}};
        vkCmdBlitImage(cb, src, VK_IMAGE_LAYOUT_GENERAL, rgba.image, VK_IMAGE_LAYOUT_GENERAL, 1, &bl, VK_FILTER_NEAREST);
        vk_full_barrier(cb);
        src = rgba.image;
    }
    VkBufferImageCopy rg = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {img_w, img_h, 1}};
    vkCmdCopyImageToBuffer(cb, src, VK_IMAGE_LAYOUT_GENERAL, slot[i].buf, 1, &rg);
    host_read_barrier(cb);
    slot[i].bg = bg_gen;
    atomic_store(&slot[i].seq, seq);
}

// ---- the panels' own picture: MHXX's colours for them (sampled from the reference screenshot), drawn as filled
// rectangles until the game's own panel graphics (custom_panel) take their place
typedef struct { float r, g, b; } Colour;
#define RGB(h) {((h) >> 16 & 0xff) / 255.0f, ((h) >> 8 & 0xff) / 255.0f, ((h) & 0xff) / 255.0f}
static _Atomic int touched = -1;  // the panel part under the finger (panel * 3 + part), -1 none: drawn lit, as on MHXX
static const Colour lit = RGB(0xf0c838);  // (a touched panel's frame: MHXX lights the panel under the finger)
static const Colour screen_bg = RGB(0x292d29);
static Colour dpad_cross = RGB(0xb7a97b), art_frame = RGB(0x8e8563), art_fill = RGB(0x6e684d), pad_frame = RGB(0xb7a97b), pad_fill = RGB(0xe6e3c5);

// [Dual Screen] PanelColor: the panels' fill, a preset or RRGGBB. MHXX keeps its sampled colours; any other colour shades
// the frames and the Hunter Arts panels from the fill (a light fill: darker frames and arts, as MHXX's; a dark one: lighter
// frames).
static void set_palette(const char *v) {
    static const struct { const char *name; uint32_t rgb; } presets[] = {
        {"Stone", 0x8c897e}, {"Slate", 0x3a4552}, {"Dark", 0x2e302c}, {"Black", 0x000000}};
    art_frame = (Colour)RGB(0x8e8563), art_fill = (Colour)RGB(0x6e684d), pad_frame = (Colour)RGB(0xb7a97b),
    pad_fill = (Colour)RGB(0xe6e3c5);  // (MHXX's, also for a value that is neither a preset nor RRGGBB)
    if (!v[0] || !strcasecmp(v, "MHXX")) return;
    uint32_t rgb = 0;
    bool found = false;
    for (size_t i = 0; i < sizeof presets / sizeof presets[0]; i++)
        if (!strcasecmp(v, presets[i].name)) rgb = presets[i].rgb, found = true;
    if (!found) {
        char *end;
        unsigned long h = strtoul(v, &end, 16);
        if (strlen(v) != 6 || *end) { LOG("[bottom-hud] PanelColor %s: not a preset or RRGGBB, MHXX's used\n", v); return; }
        rgb = (uint32_t)h;
    }
    Colour f = RGB(rgb);
    float lum = 0.3f * f.r + 0.59f * f.g + 0.11f * f.b;
    #define SCALE(c, k) ((Colour){fminf((c).r * (k), 1.0f), fminf((c).g * (k), 1.0f), fminf((c).b * (k), 1.0f)})
    #define TOWARD_WHITE(c, k) ((Colour){(c).r + (1.0f - (c).r) * (k), (c).g + (1.0f - (c).g) * (k), (c).b + (1.0f - (c).b) * (k)})
    pad_fill = f;
    if (lum >= 0.5f) pad_frame = SCALE(f, 0.78f), art_fill = SCALE(f, 0.48f), art_frame = SCALE(f, 0.62f);
    else pad_frame = TOWARD_WHITE(f, 0.22f), art_fill = SCALE(f, 0.8f), art_frame = TOWARD_WHITE(f, 0.18f);
    #undef SCALE
    #undef TOWARD_WHITE
}
// [Dual Screen] PanelBorders as drawn: MHXX only on a custom layout and with its art loaded (the panel thread's
// bottom_hud_set_mhxx_art), else Simple.
static _Atomic bool mhxx_art;
void bottom_hud_set_mhxx_art(bool loaded) { atomic_store(&mhxx_art, loaded); }
static int borders(void) {
    int b = g_config.bottom_panel_borders;
    return b == BORDERS_MHXX && !(custom_layout && atomic_load(&mhxx_art)) ? BORDERS_SIMPLE : b;
}

// ([Dual Screen] PanelBorders off: the frames in the fill's colour, the panels plain. MHXX: the same, its frames go on top
// on the panel thread.) Returns whether the colours changed since the last call (the panels are then redrawn).
static bool update_palette(void) {
    static char last[sizeof g_config.bottom_panel_colour] = "\x01";
    static int last_borders = -1;
    const char *v = g_config.bottom_panel_colour;
    if (!strcmp(last, v) && last_borders == borders()) return false;
    snprintf(last, sizeof last, "%s", v);
    last_borders = borders();
    set_palette(v);
    dpad_cross = pad_frame;  // (the D-pad's cross: in the frames' colour, borders or not)
    if (last_borders != BORDERS_SIMPLE) pad_frame = pad_fill, art_frame = art_fill;
    return true;
}

// [Dual Screen] Background: MHXX's dark grey under the panels, or black (an OLED panel's pixels off). With the wallpaper
// the background is left transparent (alpha 0) and the panel thread puts the wallpaper there (second_display.c).
static Colour background(void) { return g_config.bottom_background == BOTTOM_BG_BLACK ? (Colour){0, 0, 0} : screen_bg; }
static float background_alpha(void) { return g_config.bottom_background == BOTTOM_BG_WALLPAPER ? 0.0f : 1.0f; }

static void fill_alpha(VkCommandBuffer cb, float x0, float y0, float x1, float y1, Colour c, float alpha) {
    VkClearAttachment a = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .colorAttachment = 0,
                           .clearValue.color = {{c.r, c.g, c.b, alpha}}};
    // (each edge rounded on its own: from x0's truncation and the width's, two panels side by side left a pixel between)
    int32_t ix0 = (int32_t)lroundf(x0), iy0 = (int32_t)lroundf(y0), ix1 = (int32_t)lroundf(x1), iy1 = (int32_t)lroundf(y1);
    if (ix0 < 0) ix0 = 0;
    if (iy0 < 0) iy0 = 0;
    if (ix1 <= ix0 || iy1 <= iy0) return;
    VkClearRect r = {.rect = {{ix0, iy0}, {(uint32_t)(ix1 - ix0), (uint32_t)(iy1 - iy0)}}, .layerCount = 1};
    vkCmdClearAttachments(cb, 1, &a, 1, &r);
}
static void fill(VkCommandBuffer cb, float x0, float y0, float x1, float y1, Colour c) { fill_alpha(cb, x0, y0, x1, y1, c, 1.0f); }

// One placed panel's frames, empty: its whole cells to the background first (what it showed before goes: a panel of
// another number of Hunter Art boxes leaves no old box edge), then its boxes, the touched part lit, the D-pad's cross.
static void draw_panel(VkCommandBuffer cb, int p) {
    if (!shown(p, img_w, img_h)) return;
    float s, ox, oy;
    screen_fit(img_w, img_h, &s, &ox, &oy);
    const Kind *k = &kinds[placed[p].kind];
    if (!bg_live)  // (the GPU background: blitted before the pass, bottom_hud_flush)
        fill_alpha(cb, ox + cell_x[placed[p].col] * s, oy + cell_y[placed[p].row] * s, ox + cell_x[placed[p].col + k->cols] * s,
                   oy + cell_y[placed[p].row + k->rows] * s, background(), background_alpha());
    float r[4], x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    for (int i = 0; i < panel_boxes(p); i++) {
        box_rect(p, i, r);
        float b = 2.0f * s;
        // (the box one pixel short of the next cell: the gap between frames, as MHXX's bottom screen. PanelBorders off: to
        // the cell's edge, the panels one surface with no line of background between them)
        float gap = borders() ? s : 0.0f;
        x0 = ox + r[0] * s, y0 = oy + r[1] * s, x1 = ox + r[2] * s - gap, y1 = oy + r[3] * s - gap;
        if (bg_live) continue;
        fill(cb, x0, y0, x1, y1, k->dark ? art_frame : pad_frame);
        fill(cb, x0 + b, y0 + b, x1 - b, y1 - b, k->dark ? art_fill : pad_fill);
    }
    int t = atomic_load(&touched);
    if (t >= 0 && t / 3 == p) {  // (the touched part: a lit frame round it)
        part_rect(p, t % 3, r);
        float lx0 = ox + r[0] * s, ly0 = oy + r[1] * s, lx1 = ox + r[2] * s - s, ly1 = oy + r[3] * s - s, w = 2.0f * s;
        fill(cb, lx0, ly0, lx1, ly0 + w, lit), fill(cb, lx0, ly1 - w, lx1, ly1, lit);
        fill(cb, lx0, ly0, lx0 + w, ly1, lit), fill(cb, lx1 - w, ly0, lx1, ly1, lit);
    }
    if (placed[p].kind == K_DPAD) {  // (the D-pad panel's cross, as MHXX draws it there; its graphic is not in MHGU's files)
        float cx = (x0 + x1) * 0.5f, cy = (y0 + y1) * 0.5f, arm = 52.0f * s, half = 14.0f * s;
        fill(cb, cx - arm, cy - half, cx + arm, cy + half, dpad_cross);
        fill(cb, cx - half, cy - arm, cx + half, cy + arm, dpad_cross);
    }
}

// The whole picture to the background and every panel empty: when the image is new, the panels or the background
// changed. After that a panel is redrawn only in a frame whose HUD draws it (bottom_hud_flush), and between those
// keeps its last picture: through an area change, the full map, a cutscene's cut, where the game leaves pieces out.
static void draw_panels(VkCommandBuffer cb) {
    update_palette();
    // (the whole panel, not only the 3DS picture: a bottom screen that isn't 4:3 had black bars round it)
    if (!bg_live) fill_alpha(cb, 0, 0, (float)img_w, (float)img_h, background(), background_alpha());
    for (int p = 0; p < nplaced; p++) draw_panel(cb, p);
}

// Panel thread: is upright pixel u, v of a w x h picture on a placed panel? Everywhere else the wallpaper shows. (By place,
// not by the picture's alpha: the game's HUD pieces write alpha as they blend, inside the panels too.)
bool bottom_hud_covers(uint32_t u, uint32_t v, uint32_t w, uint32_t h) {
    float s, ox, oy;
    screen_fit(w, h, &s, &ox, &oy);
    float x = ((float)u - ox) / s, y = ((float)v - oy) / s;
    for (int p = 0; p < nplaced; p++) {
        if (!shown(p, w, h)) continue;
        const Kind *k = &kinds[placed[p].kind];
        if (x >= cell_x[placed[p].col] && x < cell_x[placed[p].col + k->cols] && y >= cell_y[placed[p].row] &&
            y < cell_y[placed[p].row + k->rows])
            return true;
    }
    return false;
}

// The panels with nothing in them, drawn by the panel thread into its own RGBA picture (w x h, upright): what the
// bottom screen shows before the game's first picture of a quest. The same rectangles as draw_panels.
static void cpu_fill_alpha(uint32_t *px, uint32_t w, uint32_t h, float x0, float y0, float x1, float y1, Colour c, uint32_t a) {
    uint32_t v = a << 24 | (uint32_t)(c.b * 255.0f) << 16 | (uint32_t)(c.g * 255.0f) << 8 | (uint32_t)(c.r * 255.0f);
    long ry0 = lroundf(y0), ry1 = lroundf(y1), rx0 = lroundf(x0), rx1 = lroundf(x1);
    for (long y = ry0 < 0 ? 0 : ry0; y < (long)h && y < ry1; y++)
        for (long x = rx0 < 0 ? 0 : rx0; x < (long)w && x < rx1; x++) px[y * w + x] = v;
}
static void cpu_fill(uint32_t *px, uint32_t w, uint32_t h, float x0, float y0, float x1, float y1, Colour c) {
    cpu_fill_alpha(px, w, h, x0, y0, x1, y1, c, 0xff);
}

void bottom_hud_empty_picture(uint32_t *px, uint32_t w, uint32_t h, bool panels) {
    if (nplaced < 0) place_panels(g_config.bottom_panels[0] ? g_config.bottom_panels : BOTTOM_PANELS_DEFAULT);
    float s, ox, oy;
    screen_fit(w, h, &s, &ox, &oy);
    update_palette();
    uint32_t a = background_alpha() > 0 ? 0xff : 0;
    cpu_fill_alpha(px, w, h, 0, 0, (float)w, (float)h, background(), a);  // (the whole panel, as draw_panels)
    if (!panels) return;  // (out of a quest: the background alone, so it shows the bottom screen is on)
    for (int p = 0; p < nplaced; p++) {
        if (!shown(p, w, h)) continue;
        const Kind *k = &kinds[placed[p].kind];
        for (int i = 0; i < panel_boxes(p); i++) {
            float r[4];
            box_rect(p, i, r);
            float gap = borders() ? s : 0.0f;
            float x0 = ox + r[0] * s, y0 = oy + r[1] * s, x1 = ox + r[2] * s - gap, y1 = oy + r[3] * s - gap, b = 2.0f * s;
            cpu_fill(px, w, h, x0, y0, x1, y1, k->dark ? art_frame : pad_frame);
            cpu_fill(px, w, h, x0 + b, y0 + b, x1 - b, y1 - b, k->dark ? art_fill : pad_fill);
        }
    }
}

// ---- [Dual Screen] PanelBorders = MHXX, on the panel thread: MHXX's wood board under the panels and its frames round
// each box, from its art (panels/mhxx.bmp, RGBA, aw wide: second_display.c), into ov (w x h). Each pixel's alpha says
// how it goes over the game's picture: MHXX_ALWAYS (the board), MHXX_ON_FILL / MHXX_ON_ART_FILL (a frame: only where
// the picture shows the box's own fill, so whatever the game draws there stays on top), 0 (the game's picture).
// The art: MHXX's frame corner (its top right, 15x15) at 0,0 and its top edge (30x15) at 16,0, their outside up (and
// right); the board (320x216, a 4x3 grid of 80x72 cells) at 0,16.
#define MHXX_FRAME 0.58f  // (MHXX's frames at this size, the gaps between panels as wide across as down)
uint32_t bottom_hud_layout_gen(void) { return atomic_load(&layout_gen); }
static uint32_t pack(Colour c) {
    return 0xffu << 24 | (uint32_t)lroundf(c.b * 255.0f) << 16 | (uint32_t)lroundf(c.g * 255.0f) << 8 | (uint32_t)lroundf(c.r * 255.0f);
}
void bottom_hud_fills(uint32_t *pad, uint32_t *art) { *pad = pack(pad_fill), *art = pack(art_fill); }

void bottom_hud_mhxx_picture(uint32_t *ov, uint32_t w, uint32_t h, const uint32_t *art, uint32_t aw) {
    memset(ov, 0, (size_t)w * h * 4);
    if (nplaced < 0) place_panels(g_config.bottom_panels[0] ? g_config.bottom_panels : BOTTOM_PANELS_DEFAULT);
    float s, ox, oy;
    screen_fit(w, h, &s, &ox, &oy);
    int rows = grid_rows(w, h);
    #define BOARD(x, y) art[(size_t)(16 + (y)) * aw + (x)]
    // (the board on the 3DS's grid, one texel a unit: plain wood from inside MHXX's first cell to the panel's edges, its
    // line (2 texels and an edge each side) at each cell boundary, its diamond stud where the lines cross, half of one at
    // the grid's edges: the lines and studs within the grid and a texel round it, as MHXX's board ends there)
    int gx0 = (int)floorf(-ox / s) - 1, gy0 = (int)floorf(-oy / s) - 1;
    int bw = (int)ceilf((float)w / s) + 3, bh = (int)ceilf((float)h / s) + 3;
    int lx0 = cell_x[0] - 2 - gx0, ly0 = cell_y[0] - 2 - gy0, lx1 = cell_x[4] + 1 - gx0, ly1 = cell_y[rows] + 1 - gy0;
    uint32_t *b = malloc((size_t)bw * bh * 4);
    if (!b) return;
    #define IN_GRID(x, y) ((x) >= lx0 && (x) < lx1 && (y) >= ly0 && (y) < ly1)
    for (int y = 0; y < bh; y++)
        for (int x = 0; x < bw; x++) b[y * bw + x] = BOARD(4 + x % 72, 4 + y % 64);
    for (int i = 0; i <= 4; i++)
        for (int y = ly0, X = cell_x[i] - gx0 - 1; y < ly1; y++)
            for (int d = -2; d <= 1; d++)
                if (IN_GRID(X + d, y)) b[y * bw + X + d] = BOARD(80 + d, 30);
    for (int i = 0; i <= rows; i++)
        for (int x = lx0, Y = cell_y[i] - gy0 - 1; x < lx1; x++)
            for (int d = -2; d <= 1; d++)
                if (IN_GRID(x, Y + d)) b[(Y + d) * bw + x] = BOARD(40, 72 + d);
    for (int i = 0; i <= 4; i++)
        for (int j = 0; j <= rows; j++)
            for (int dy = -6, X = cell_x[i] - gx0 - 1, Y = cell_y[j] - gy0 - 1; dy <= 6; dy++)
                for (int dx = -7; dx <= 7; dx++) {
                    uint32_t c = BOARD(80 + dx, 72 + dy);
                    if ((c & 0xff) < 170 && IN_GRID(X + dx, Y + dy)) b[(Y + dy) * bw + X + dx] = c;
                }
    #undef IN_GRID
    for (uint32_t v = 0; v < h; v++)
        for (uint32_t u = 0; u < w; u++) {
            int x = (int)floorf(((float)u + 0.5f - ox) / s) - gx0, y = (int)floorf(((float)v + 0.5f - oy) / s) - gy0;
            if (x >= 0 && x < bw && y >= 0 && y < bh) ov[v * w + u] = (b[y * bw + x] & 0xffffffu) | MHXX_ALWAYS;
        }
    // (each box: its fill to the game's picture, its frame's 15 texels at each edge to MHXX's frame)
    float t = MHXX_FRAME * s;
    for (int p = 0; p < nplaced; p++) {
        if (!shown(p, w, h)) continue;
        uint32_t on = kinds[placed[p].kind].dark ? MHXX_ON_ART_FILL : MHXX_ON_FILL;
        for (int i = 0; i < panel_boxes(p); i++) {
            float r[4];
            box_rect(p, i, r);
            float x0 = ox + r[0] * s, y0 = oy + r[1] * s, x1 = ox + r[2] * s - s, y1 = oy + r[3] * s - s;
            long u0 = lroundf(x0), v0 = lroundf(y0), u1 = lroundf(x1), v1 = lroundf(y1);
            for (long v = v0 < 0 ? 0 : v0; v < v1 && v < (long)h; v++)
                for (long u = u0 < 0 ? 0 : u0; u < u1 && u < (long)w; u++) {
                    int dl = (int)(((float)(u - u0) + 0.5f) / t), dr = (int)(((float)(u1 - u) - 0.5f) / t);
                    int dt = (int)(((float)(v - v0) + 0.5f) / t), db = (int)(((float)(v1 - v) - 0.5f) / t);
                    int dx = dl < dr ? dl : dr, dy = dt < db ? dt : db;
                    uint32_t c, *o = &ov[v * w + u];
                    if (dx < 15 && dy < 15) c = art[(size_t)dy * aw + 14 - dx];  // (a corner)
                    else if (dy < 15) c = art[(size_t)dy * aw + 16 + dl % 30];  // (the top or bottom)
                    else if (dx < 15) c = art[(size_t)dx * aw + 16 + dt % 30];  // (a side: the top edge turned)
                    else { *o = 0; continue; }
                    uint32_t cr = c & 0xff, cg = c >> 8 & 0xff, cb = c >> 16 & 0xff;
                    if (c >> 24 < 0x80) continue;  // (outside the frame's rounded corner: the board)
                    if (cr > 215 && cg > 215 && cb > 180) *o = 0;  // (the frame's own cream inside: the box's fill)
                    else *o = (c & 0xffffffu) | on;
                }
        }
    }
    #undef BOARD
    free(b);
}

// ---- flush: the panels, the recorded draws, then the copy
#define MAP_MARGIN 0.06f  // (of the map panel's width and height, on each side)
// The minimap this pass: the outline of its largest piece, the map picture, as far as the game's scissor shows it. The
// zone view and the whole-area view (Y in the pause menu, after the map is taken) draw the same piece at the same place
// with other vertices, and every area its own size: the panel fits what is drawn, on any map.
static Source map_src;
static bool map_src_found;
static void find_map(const BottomDraw *d, int n) {
    map_src_found = false;
    float best = 0;
    for (int i = 0; i < n; i++) {
        if (base_kind(placed[d[i].group / 3].kind) != K_MAP) continue;
        float x0 = fmaxf(d[i].outline[0], d[i].clip[0]), y0 = fmaxf(d[i].outline[1], d[i].clip[1]);
        float x1 = fminf(d[i].outline[2], d[i].clip[2]), y1 = fminf(d[i].outline[3], d[i].clip[3]);
        float area = (x1 - x0) * (y1 - y0);
        if (x1 > x0 && y1 > y0 && area > best) best = area, map_src = (Source){105.0f, x0, y0, x1, y1}, map_src_found = true;
    }
    // (no map picture: before the map is taken from the supply box the whole-area view draws only its markers, which
    // keep their place in the minimap's own frame)
    if (best < 60.0f * 60.0f) map_src_found = false;
}

// A Hunter Art's two parts in its row (row 0; each next row 50 lower, hudtrace 2026-11-21): the name bar and the button
// prompt left of it (ZL + the button). In the Art's box the bar goes on top, as wide as the box, and the prompt below it,
// centred, as MHXX lays out its Hunter Arts panels.
static const Source art_bar = {100.0f, 722.0f, 565.0f, 962.0f, 612.0f}, art_prompt = {100.0f, 656.0f, 580.0f, 726.0f, 612.0f};
#define ART_ROW_STEP 50.0f
static void art_layout(const BottomDraw *d, int sub, float r[4], Source *src) {
    // (by the piece's centre: the button reaches 726; a piece of unknown outline stays with the bar)
    bool prompt = d->outline[2] > 0 && (d->outline[0] + d->outline[2]) * 0.5f < art_bar.x0;
    *src = prompt ? art_prompt : art_bar;
    src->y0 += ART_ROW_STEP * (float)sub, src->y1 += ART_ROW_STEP * (float)sub;
    r[2] -= 1.0f, r[3] -= 1.0f;  // (the box as drawn: one pixel short of the next, draw_panels)
    float w = r[2] - r[0], h = r[3] - r[1];
    r[0] += 0.04f * w, r[2] -= 0.04f * w;
    if (prompt) r[1] += 0.64f * h, r[3] -= 0.06f * h;
    else r[1] += 0.08f * h, r[3] = r[1] + 0.54f * h;
}

// The status panel's gauges further apart than the game draws them (on the main screen they nearly touch): the stamina
// bar down by GAUGE_GAP, the sharpness gauge by twice that, a piece that spans both bars (their bracket) stretched down
// to reach both. By each piece's outline on the canvas (measured 2026-12-18: the health bar and its trim y 15..24, the
// stamina bar 29..33, the sharpness gauge 40..58, all right of the clock, which ends at about x 100).
#define GAUGE_GAP 7.0f  // (5 left the bars touching on the bottom screen; 10 with BAR_TALL 1.7)
static void status_spacing(const BottomDraw *d, float k, float *vy, float *ky) {
    const float *o = d->outline;
    if (o[2] <= o[0] || o[0] < 75.0f) return;  // (outline unknown, or the clock's (its pieces start at 10..56; the
                                               // mirrored bar ends, bottom_mirror_cap, at 78))
    float h = o[3] - o[1], cy = (o[1] + o[3]) * 0.5f;
    if (h > 40.0f) return;
    if (h > 24.0f && cy < 37.0f) {  // (across both bars: its top stays, its bottom goes down with the stamina bar. Not
        // above 14: each bar's frame (16 tall) was stretched too, so the gap closed)
        float st = (h + GAUGE_GAP) / h;
        *vy += k * o[1] * (1.0f - st), *ky = k * st;
    } else if (cy >= 37.0f) *vy += 2.0f * GAUGE_GAP * k;
    else if (cy >= 27.0f) *vy += GAUGE_GAP * k;
}

// The status panel in two rows (the player's layout, 2026-12-18): the health and stamina bars across the whole panel,
// a maxed bar (its end at x 1086) reaching its right edge; under them the clock, and next to it the sharpness gauge and
// whatever the weapon adds there. Each piece by its outline on the canvas: the clock's start left of x 75 (its pieces from 10 to 56; a mirrored bar end at 78), the bars'
// pieces lie above y 37 (their middle), the gauges' below. One of unknown outline goes with the clock.
// Sets the piece's viewport (vx, vy, scale k, height scale ky) and the part of the picture it may draw in (box).
// Where a status piece goes, by its outline: 0 the clock (or unknown), 1 the bars, 2 the sharpness gauge (its middle
// above y 64), 3 a weapon's gauge under it on the main screen (the hunting horn's notes, y 64..96; phials, shells).
static int status_class(const BottomDraw *d) {
    const float *o = d->outline;
    if (!(o[2] > o[0]) || o[0] < 75.0f) return 0;
    float cy = (o[1] + o[3]) * 0.5f;
    return cy < 37.0f ? 1 : cy < 64.0f ? 2 : 3;
}
// The sharpness gauge's and the weapon gauge's outlines on the canvas this pass (bottom_hud_flush): status_layout puts them
// side by side beside the clock, each centred on the row. No weapon gauge: width 0.
static float sharp_box[4] = {106.0f, 32.0f, 204.0f, 64.0f}, weapon_box[4];

static void status_layout(const BottomDraw *d, int p, float s, float ox, float oy, float *vx, float *vy, float *k,
                          float *ky, float box[4]) {
    float X0 = ox + (cell_x[placed[p].col] + 2.0f) * s, X1 = ox + (cell_x[placed[p].col + 4] - 3.0f) * s;
    float Y0 = oy + (cell_y[placed[p].row] + 2.0f) * s, Y1 = oy + (cell_y[placed[p].row + 1] - 3.0f) * s;
    float W = X1 - X0, H = Y1 - Y0, padx = 0.03f * W, pady = 0.08f * H;
    // (the bars: x 100..1090, y 10..42 and the stamina bar's GAUGE_GAP; BAR_TALL times as tall as wide scale: at the
    // width's scale alone they were thin lines, hard to read)
    #define BAR_TALL 1.85f  // (1.8 with FILL_THICK 2.5 looked too thick, 1.0 (the main screen's) too thin, 1.4 good but a touch thin, 1.55 a smidge thin, 1.7 still: with GAUGE_GAP 7 the pair as tall as at 1.7 with 10)
    // (from the mirrored end piece's left edge (x 78: bottom_mirror_cap) to a maxed bar's end (1086), lined up with the
    // clock's left edge under them and as far from the panel's right edge)
    float bl = X0 + padx;
    float kb = (X1 - padx - bl) / (1086.0f - 78.0f), kby = BAR_TALL * kb, btop = Y0 + pady, bh = (32.0f + GAUGE_GAP) * kby;
    const float *o = d->outline;
    int cls = status_class(d);
    bool clock = cls == 0, bars = cls == 1;
    if (bars) {
        *k = kb, *ky = kby, *vx = bl - 78.0f * kb, *vy = btop - 10.0f * kby;
        status_spacing(d, kby, vy, ky);
        // (the colour fills, 4 units tall in their 16-unit frames (health y 20..24, stamina 29.5..33.5): FILL_THICK times
        // that about their middle, still inside the frames; the frames and end pieces as they are)
        #define FILL_THICK 1.0f
        float fh = o[3] - o[1], fc = (o[1] + o[3]) * 0.5f;
        if (fh <= 6.0f && o[2] - o[0] > 30.0f) *vy += fc * *ky * (1.0f - FILL_THICK), *ky *= FILL_THICK;
        box[0] = X0 + padx * 0.5f, box[1] = Y0, box[2] = X1 - padx * 0.5f, box[3] = btop + bh + pady * 0.5f;
        return;
    }
    // (the row under them: the clock (x 8..106, y 10..104) its height, the gauges at its scale beside it, their middle (the
    // sharpness gauge's, y 48) level with the clock's (59))
    float ltop = btop + bh + 0.06f * H, lbot = Y1 - pady, kc = (lbot - ltop) / 94.0f, left = X0 + padx;
    *k = *ky = kc;
    if (clock) {
        *vx = left - 8.0f * kc, *vy = ltop - 10.0f * kc;
        box[0] = left, box[1] = ltop - pady * 0.5f, box[2] = left + 98.0f * kc, box[3] = Y1;
    } else {
        // (the sharpness gauge, and right of it a weapon's gauge (on the main screen under it), at one scale: the taller of
        // them GAUGE_FILL of the row's height, as long as both fit across. Stacked, at the clock's scale, they were small
        // and the pair sat low)
        #define GAUGE_FILL 0.6f
        // (GAUGE_GAP_X of the panel's width after the clock and between the gauges: 2% looked tight)
        #define GAUGE_GAP_X 0.035f
        float gl = left + 98.0f * kc + GAUGE_GAP_X * W, gap = GAUGE_GAP_X * W, rc = (ltop + lbot) * 0.5f;
        float sw = fmaxf(sharp_box[2] - sharp_box[0], 0.0f), ww = fmaxf(weapon_box[2] - weapon_box[0], 0.0f);
        float th = fmaxf(sw > 0 ? sharp_box[3] - sharp_box[1] : 0.0f, ww > 0 ? weapon_box[3] - weapon_box[1] : 0.0f);
        float sgap = sw > 0 && ww > 0 ? gap : 0.0f;
        float gk = GAUGE_FILL * (lbot - ltop) / fmaxf(th, 1.0f), room = X1 - padx - gl - sgap;
        if ((sw + ww) * gk > room) gk = room / fmaxf(sw + ww, 1.0f);
        const float *gb = cls == 2 ? sharp_box : weapon_box;
        float x = cls == 2 ? gl : gl + sw * gk + sgap;
        *k = *ky = gk, *vx = x - gb[0] * gk, *vy = rc - (gb[1] + gb[3]) * 0.5f * gk;
        box[0] = x - 0.005f * W, box[2] = cls == 2 ? x + sw * gk + gap * 0.5f : X1 - padx * 0.5f;
        box[1] = ltop - pady * 0.5f, box[3] = Y1;
    }
}

static void replay_at(VkCommandBuffer cb, const BottomDraw *d, float vx, float vy, float k, float ky, float left, float top,
                      float w, float h);
static void replay(VkCommandBuffer cb, const BottomDraw *d) {
    if (d->group == PREVIEW_GROUP + 2) {  // (the window: fitted and centred, a margin round it; the dim over all)
        const Source *g = &window_src;
        float mw = (float)img_w * 0.03f, mh = (float)img_h * 0.03f, sw = (float)img_w - 2.0f * mw, sh = (float)img_h - 2.0f * mh;
        float k = fminf(sw / (g->x1 - g->x0), sh / (g->y1 - g->y0));
        float left = mw + (sw - (g->x1 - g->x0) * k) * 0.5f, top = mh + (sh - (g->y1 - g->y0) * k) * 0.5f;
        replay_at(cb, d, left - g->x0 * k, top - g->y0 * k, k, k, 0.0f, 0.0f, (float)img_w, (float)img_h);
        return;
    }
    if (d->group >= PREVIEW_GROUP) {  // (the quest card and help box: fitted to the whole picture, a margin round them,
                                      // each centred across it)
        const Source *g = &preview_all;
        float mw = (float)img_w * 0.03f, mh = (float)img_h * 0.03f, sw = (float)img_w - 2.0f * mw, sh = (float)img_h - 2.0f * mh;
        float k = fminf(sw / (g->x1 - g->x0), sh / (g->y1 - g->y0));
        float h = (g->y1 - g->y0) * k, top = mh + (sh - h) * 0.5f;
        float vx = (float)img_w * 0.5f - preview_mid[d->group - PREVIEW_GROUP] * k;
        replay_at(cb, d, vx, top - g->y0 * k, k, k, 0.0f, top, (float)img_w, h);
        return;
    }
    int p = d->group / 3, sub = d->group % 3;
    const Source *g = &kinds[placed[p].kind].src[sub];
    static const Source map_frame = {105.0f, 1030.0f, 130.0f, 1200.0f, 315.0f};
    if (base_kind(placed[p].kind) == K_MAP) g = map_src_found ? &map_src : &map_frame;
    float s, ox, oy, r[4];
    screen_fit(img_w, img_h, &s, &ox, &oy);
    part_rect(p, sub, r);
    if (placed[p].kind == K_MAP2) {  // (a margin round the map: fitted to the panel's edges, its area numbers were cut off)
        float mx = (r[2] - r[0]) * MAP_MARGIN, my = (r[3] - r[1]) * MAP_MARGIN;
        r[0] += mx, r[2] -= mx, r[1] += my, r[3] -= my;
    }
    Source art_part;
    if (placed[p].kind == K_ARTS3C) {  // (the whole row as the game draws it, button and gauge together)
        // (measured: a row's pieces span x 694..962, y 565..612 for the top row; the box from the prompt's 656 left it off
        // centre to the right)
        art_part = (Source){100.0f, 690.0f, art_bar.y0 + ART_ROW_STEP * (float)sub, 966.0f, art_bar.y1 + ART_ROW_STEP * (float)sub};
        // (one frame round all of them: inside it, as drawn (its 2-pixel frame, its bottom and right edge one pixel short:
        // draw_panel), a row per art equipped with 6% of the row above and below the art. A frame per art and 12% each
        // left them too small, 3 arts in 2x1)
        const Kind *kk = &kinds[placed[p].kind];
        float ix0 = cell_x[placed[p].col] + 2.0f, ix1 = cell_x[placed[p].col + kk->cols] - 3.0f;
        float iy0 = cell_y[placed[p].row] + 2.0f, iy1 = cell_y[placed[p].row + kk->rows] - 3.0f;
        int n = art_count(p), i = art_place(p, sub);
        float rh = (iy1 - iy0) / (float)n, pad = 0.06f * rh, w = ix1 - ix0;
        r[0] = ix0 + 0.03f * w, r[2] = ix1 - 0.03f * w, r[1] = iy0 + rh * (float)i + pad, r[3] = iy0 + rh * (float)(i + 1) - pad;
        g = &art_part;
    } else if (kinds[placed[p].kind].nsrc == 3) art_layout(d, sub, r, &art_part), g = &art_part;
    if (placed[p].kind == K_PALICO2) {
        // (the party list fitted 2 units in from the panel's top and bottom: fitted to its full height, its last row sat on
        // the frame's lower lines)
        r[1] += 2.0f, r[3] -= 2.0f;
    }
    float sw = (r[2] - r[0]) * s, sh = (r[3] - r[1]) * s;
    float k = sw / (g->x1 - g->x0) < sh / (g->y1 - g->y0) ? sw / (g->x1 - g->x0) : sh / (g->y1 - g->y0);
    float w = (g->x1 - g->x0) * k, h = (g->y1 - g->y0) * k;
    float left = ox + r[0] * s + (sw - w) * 0.5f, top = oy + r[1] * s + (sh - h) * 0.5f;
    if (placed[p].kind == K_PALICO2 && sub == 1) {
        // (the party's status icons (burn, poison: on the main screen right of each name, x 239..262): drawn as the names
        // are, the panel part reaching on to the panel's right edge)
        g = &kinds[K_PALICO2].src[0];
        k = sw / (g->x1 - g->x0) < sh / (g->y1 - g->y0) ? sw / (g->x1 - g->x0) : sh / (g->y1 - g->y0);
        w = (g->x1 - g->x0) * k, h = (g->y1 - g->y0) * k;
        left = ox + r[0] * s + (sw - w) * 0.5f, top = oy + r[1] * s + (sh - h) * 0.5f;
        w = ox + r[2] * s - 2.0f * s - left;
    }
    float vx = left - g->x0 * k, vy = top - g->y0 * k, ky = k;
    if (placed[p].kind == K_STATUS2) {
        float box[4];
        status_layout(d, p, s, ox, oy, &vx, &vy, &k, &ky, box);
        left = box[0], top = box[1], w = box[2] - box[0], h = box[3] - box[1];
    }
    replay_at(cb, d, vx, vy, k, ky, left, top, w, h);
}
// A piece drawn with the game's canvas at (vx, vy), k units a pixel (ky down), inside its part (left, top, w, h).
static void replay_at(VkCommandBuffer cb, const BottomDraw *d, float vx, float vy, float k, float ky, float left, float top,
                      float w, float h) {
    // (flipped as exec.c set_viewport does, so the pieces come out as the game's own pass draws them)
    VkViewport vp = {vx, vy + 720.0f * ky, 1280.0f * k, -720.0f * ky, 0.0f, 1.0f};
    // (the panel part, narrowed to the game's own scissor for the piece)
    float c0 = fmaxf(left, vx + d->clip[0] * k), c1 = fmaxf(top, vy + d->clip[1] * ky);
    float c2 = fminf(left + w, vx + d->clip[2] * k), c3 = fminf(top + h, vy + d->clip[3] * ky);
    if (c0 < 0) c0 = 0;
    if (c1 < 0) c1 = 0;
    if (c2 <= c0 || c3 <= c1) return;
    VkRect2D sc = {{(int32_t)c0, (int32_t)c1}, {(uint32_t)(c2 - c0), (uint32_t)(c3 - c1)}};
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, d->pipe);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, d->layout, 0, 2, d->sets, 0, NULL);
    for (uint32_t s = 0; s < 17; s++)
        if (d->vb_mask >> s & 1) vkCmdBindVertexBuffers(cb, s, 1, &d->vb[s], &d->vo[s]);
    vkCmdSetViewport(cb, 0, 1, &vp);
    vkCmdSetScissor(cb, 0, 1, &sc);
    vkCmdSetBlendConstants(cb, d->blend);
    vkCmdSetDepthBias(cb, 0.0f, 0.0f, 0.0f);
    if (d->indexed) {
        vkCmdBindIndexBuffer(cb, d->ib, d->io, d->it);
        vkCmdDrawIndexed(cb, d->count, d->inst, 0, d->base_vertex, d->base_inst);
    } else {
        vkCmdDraw(cb, d->count, d->inst, d->first, d->base_inst);
    }
}

// (measuring) Every 10 s in a quest, each panel's pieces' outline on the game's canvas, from their vertices: where the
// game really draws them, to size the panels' canvas parts by.
static void log_extents(const BottomDraw *d, int n) {
    static uint64_t last;
    if (g_present_count < last + 600) return;
    last = g_present_count;
    for (int p = 0; p < nplaced && p < MAX_PLACED; p++) {
        float x0 = INFINITY, y0 = INFINITY, x1 = -INFINITY, y1 = -INFINITY;
        int cnt = 0;
        for (int i = 0; i < n; i++) {
            if (d[i].group / 3 != p || d[i].outline[2] <= d[i].outline[0]) continue;
            x0 = fminf(x0, d[i].outline[0]), y0 = fminf(y0, d[i].outline[1]);
            x1 = fmaxf(x1, d[i].outline[2]), y1 = fmaxf(y1, d[i].outline[3]);
            cnt++;
        }
        if (cnt) LOG("[bottom-hud] extent %s: %d pieces, x %.1f..%.1f y %.1f..%.1f\n", kinds[placed[p].kind].name, cnt, x0, x1, y0, y1);
        static int status_lists;  // (the status panel's pieces one by one, every minute: how status_spacing sorts them)
        if (base_kind(placed[p].kind) == K_STATUS && status_lists++ % 6 == 0)
            for (int i = 0; i < n; i++)
                if (d[i].group / 3 == p)
                    LOG("[bottom-hud] status piece %.1f,%.1f..%.1f,%.1f\n", d[i].outline[0], d[i].outline[1], d[i].outline[2], d[i].outline[3]);
    }
}

// ---- the panels' background on the GPU (bottom_hud_set_background): with a wallpaper or MHXX's borders the panel thread
// laid them over every picture, pixel by pixel (5 ms a picture on the Thor, a third of a core at 60). Made once on the
// panel thread when they change, here they're blits: under before a panel's pieces, over after the pass.
typedef struct { uint32_t *under, *over, w, h, gen; int32_t (*rects)[4]; int nrects; bool panels_same; } BgPack;
static _Atomic(BgPack *) bg_new;
static _Atomic uint32_t bg_count;
static TexBackend bg_under, bg_over;
static int32_t (*bg_rects)[4];
static int bg_nrects;

uint32_t bottom_hud_set_background(uint32_t *under, uint32_t *over, int32_t (*rects)[4], int nrects, uint32_t w, uint32_t h,
                                   bool panels_same) {
    BgPack *p = malloc(sizeof *p);
    if (!p) { free(under), free(over), free(rects); return 0; }
    uint32_t gen = under ? atomic_fetch_add(&bg_count, 1) + 1 : 0;
    *p = (BgPack){under, over, w, h, gen, rects, nrects, panels_same};
    BgPack *old = atomic_exchange(&bg_new, p);
    if (old) free(old->under), free(old->over), free(old->rects), free(old);
    return gen;
}
uint32_t bottom_hud_taken_bg(void) { return atomic_load(&taken_bg); }

static bool blit_dst_ok(void) {
    static VkFormat checked;
    static bool ok;
    if (checked != att[0].format) {
        VkFormatProperties fp;
        vkGetPhysicalDeviceFormatProperties(g_vk.phys, att[0].format, &fp);
        ok = fp.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT;
        checked = att[0].format;
        if (!ok) LOG("[bottom-hud] the HUD's format %d takes no blits: the background stays on the panel thread\n", checked);
    }
    return ok;
}

// A background the panel thread made since the last pass, uploaded (outside the render pass). True: the picture to be
// drawn again on it, its panels emptied. Not when only the wallpaper round them changed (a scene's, a fade): the panels
// keep what they show (drawn again, they stayed empty until the game drew them next, the whole of an area change),
// and the over-rectangles lay the new wallpaper after each pass.
static bool bg_update(VkCommandBuffer cb) {
    BgPack *p = atomic_exchange(&bg_new, NULL);
    if (!p) {
        if (bg_live && (bg_under.width != img_w || bg_under.height != img_h)) bg_live = false, bg_gen = 0;
        return false;
    }
    bool was = bg_live, keep = was && p->panels_same;
    bg_live = false, bg_gen = 0;
    if (p->under && p->w == img_w && p->h == img_h && blit_dst_ok()) {
        if (bg_under.width != img_w || bg_under.height != img_h || !bg_under.image) {
            if (bg_under.image) vk_defer_image(bg_under.image, bg_under.mem), vk_defer_image(bg_over.image, bg_over.mem);
            memset(&bg_under, 0, sizeof bg_under), memset(&bg_over, 0, sizeof bg_over);
            VkImageUsageFlags u = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
            if (!make_image(&bg_under, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT, u) ||
                !make_image(&bg_over, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT, u)) {
                LOG("[bottom-hud] no memory for the GPU background\n");
                if (bg_under.image) vk_defer_image(bg_under.image, bg_under.mem);
                if (bg_over.image) vk_defer_image(bg_over.image, bg_over.mem);
                memset(&bg_under, 0, sizeof bg_under), memset(&bg_over, 0, sizeof bg_over);
            }
        }
        if (bg_under.image) {
            uint64_t size = (uint64_t)img_w * img_h * 4;
            VkBufferImageCopy rg = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {img_w, img_h, 1}};
            vk_full_barrier(cb);
            VkSpan s = vk_transient_copy(p->under, size, 16);
            rg.bufferOffset = s.off;
            vkCmdCopyBufferToImage(cb, s.buf, bg_under.image, VK_IMAGE_LAYOUT_GENERAL, 1, &rg);
            s = vk_transient_copy(p->over, size, 16);
            rg.bufferOffset = s.off;
            vkCmdCopyBufferToImage(cb, s.buf, bg_over.image, VK_IMAGE_LAYOUT_GENERAL, 1, &rg);
            vk_full_barrier(cb);
            free(bg_rects);
            bg_rects = p->rects, p->rects = NULL, bg_nrects = p->nrects;
            bg_live = true, bg_gen = p->gen;
            if (!was) LOG("[bottom-hud] the panels' background on the GPU (%d over-rectangles)\n", bg_nrects);
        }
    }
    if (was && !bg_live) LOG("[bottom-hud] the panels' background back on the panel thread\n");
    free(p->under), free(p->over), free(p->rects), free(p);
    return !(keep && bg_live);
}

// src's rectangles (x0, y0, x1, y1) blitted 1:1 into the HUD image (any format: a blit converts).
static void bg_blit(VkCommandBuffer cb, VkImage src, const int32_t (*r)[4], int n) {
    enum { BATCH = 256 };
    VkImageBlit bl[BATCH];
    int k = 0;
    for (int i = 0; i < n; i++) {
        int32_t x0 = r[i][0] < 0 ? 0 : r[i][0], y0 = r[i][1] < 0 ? 0 : r[i][1];
        int32_t x1 = r[i][2] > (int32_t)img_w ? (int32_t)img_w : r[i][2], y1 = r[i][3] > (int32_t)img_h ? (int32_t)img_h : r[i][3];
        if (x1 <= x0 || y1 <= y0) continue;
        bl[k++] = (VkImageBlit){.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .srcOffsets = {{x0, y0, 0}, {x1, y1, 1}},
                                .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstOffsets = {{x0, y0, 0}, {x1, y1, 1}}};
        if (k == BATCH || i == n - 1) {
            vkCmdBlitImage(cb, src, VK_IMAGE_LAYOUT_GENERAL, att[0].b.image, VK_IMAGE_LAYOUT_GENERAL, (uint32_t)k, bl, VK_FILTER_NEAREST);
            k = 0;
        }
    }
    if (k) vkCmdBlitImage(cb, src, VK_IMAGE_LAYOUT_GENERAL, att[0].b.image, VK_IMAGE_LAYOUT_GENERAL, (uint32_t)k, bl, VK_FILTER_NEAREST);
}

// A placed panel's cells in pixels, as draw_panel's first fill rounds them.
static void cells_px(int p, int32_t r[4]) {
    float s, ox, oy;
    screen_fit(img_w, img_h, &s, &ox, &oy);
    const Kind *k = &kinds[placed[p].kind];
    r[0] = (int32_t)lroundf(ox + cell_x[placed[p].col] * s), r[1] = (int32_t)lroundf(oy + cell_y[placed[p].row] * s);
    r[2] = (int32_t)lroundf(ox + cell_x[placed[p].col + k->cols] * s), r[3] = (int32_t)lroundf(oy + cell_y[placed[p].row + k->rows] * s);
}

// The quest card's pass (PREVIEW_GROUP): the picture whole each time, the background (the quest board picture) and the
// card's n pieces (draws) over it, no panels.
static bool flush_preview(VkCommandBuffer cb, VkRenderPass rp, const VkFormat *color, uint32_t ncolor, VkFormat depth,
                          uint32_t samples, uint64_t seq, int n) {
    if (samples != 1 || !ensure_images(color, ncolor, depth) || !ensure_slots()) return false;
    atomic_store(&preview_shown, true);
    need_full = true;  // (the panels drawn whole when they come back)
    vk_full_barrier(cb);
    bg_update(cb);
    cleared_frame = g_present_count;
    VkClearColorValue black = {{0, 0, 0, background_alpha()}};
    VkImageSubresourceRange rg = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdClearColorImage(cb, att[0].b.image, VK_IMAGE_LAYOUT_GENERAL, &black, 1, &rg);
    vk_full_barrier(cb);
    // (under it the scene's wallpaper as the panel thread shows it in town: the GPU background has the panels' board
    // and frames in it)
    bool under = false;
#ifdef __ANDROID__
    VkImage wp;
    uint32_t ww, wh;
    if (bottom_present_active() && bottom_present_wallpaper(cb, &wp, &ww, &wh)) {
        VkImageBlit b = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .srcOffsets = {{0, 0, 0}, {(int32_t)ww, (int32_t)wh, 1}},
                         .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                         .dstOffsets = {{0, 0, 0}, {(int32_t)img_w, (int32_t)img_h, 1}}};
        vkCmdBlitImage(cb, wp, VK_IMAGE_LAYOUT_GENERAL, att[0].b.image, VK_IMAGE_LAYOUT_GENERAL, 1, &b, VK_FILTER_LINEAR);
        vk_full_barrier(cb);
        under = true;
    }
#endif
    if (!under && bg_live) {
        int32_t r[1][4] = {{0, 0, (int32_t)img_w, (int32_t)img_h}};
        bg_blit(cb, bg_under.image, (const int32_t (*)[4])r, 1), vk_full_barrier(cb);
    }
    VkImageView views[9];
    for (uint32_t i = 0; i < natt; i++) views[i] = att[i].view;
    VkRenderPassBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, .renderPass = rp,
                                .framebuffer = vk_framebuffer(rp, views, natt, img_w, img_h),
                                .renderArea = {{0, 0}, {img_w, img_h}}};
    vkCmdBeginRenderPass(cb, &bi, VK_SUBPASS_CONTENTS_INLINE);
    for (int i = 0; i < n; i++) replay(cb, &draws[i]);
    vkCmdEndRenderPass(cb);
    vk_full_barrier(cb);
    flush_frame = g_present_count;
#ifdef __ANDROID__
    if (bottom_present_active()) return true;
#endif
    copy_out(cb, seq);
    return true;
}

// The panels' holds through a moment without some of their pieces (bottom_hud_flush): the party list's longest list
// lately, the status panel's weapon gauge lately. A loading screen since (an area change, shown on the bottom screen
// too: SCENE_LOADING) ends them: the panels start from what the new area draws, not the last area's picture.
static int most[MAX_PLACED];
static uint64_t most_frame[MAX_PLACED], weapon_frame[MAX_PLACED];

bool bottom_hud_flush(VkCommandBuffer cb, VkRenderPass rp, const VkFormat *color, uint32_t ncolor, VkFormat depth,
                      uint32_t samples, uint64_t seq) {
    int n = ndraws;
    ndraws = 0;
    if (nplaced >= 0 && strcmp(placed_from, g_config.bottom_panels)) nplaced = -1;  // (the settings menu changed them)
    if (n) atomic_store(&last_piece_frame, g_present_count);
    if (!n || !atomic_load(&want_w)) return false;  // (only a pass that drew panel pieces: other passes, a shadow map's
                                                     // depth-only one among them, are never touched)
    {
        static uint64_t seen_loading;
        uint64_t lf = atomic_load(&loading_frame);
        if (lf != seen_loading) {
            seen_loading = lf;
            memset(most, 0, sizeof most), memset(most_frame, 0, sizeof most_frame), memset(weapon_frame, 0, sizeof weapon_frame);
            need_full = true;  // (the panels drawn again whole: nothing kept from before)
        }
    }
    {  // (the quest card: a pass of its own, its pieces only)
        int m = 0;
        for (int i = 0; i < n; i++)
            if (draws[i].group >= PREVIEW_GROUP) draws[m++] = draws[i];
        if (m) return flush_preview(cb, rp, color, ncolor, depth, samples, seq, m);
        if (atomic_exchange(&preview_shown, false)) need_full = true;  // (the panels again: drawn whole)
    }
    bool first = cleared_frame != g_present_count;  // (the first of this frame's HUD passes)
    if (samples != 1) {
        static bool told;
        if (!told) told = true, LOG("[bottom-hud] the HUD pass is multisampled: not drawn\n");
        return false;
    }
    for (int p = 0; p < nplaced && p < MAX_PLACED; p++) {  // (the art rows this pass drew: the arts equipped)
        if (kinds[placed[p].kind].nsrc != 3) continue;
        int m = 0;
        for (int i = 0; i < n; i++)
            if (draws[i].group / 3 == p) m |= 1 << draws[i].group % 3;
        // (more arts at once; fewer only once they've held 30 frames, so a row the game skips for a moment (a gauge
        // flashing) doesn't make the panel jump)
        // (but at a quest's start, the panel's first pieces after a second or more without them: the rows drawn at once.
        // Waiting there showed the arts in the rows of the last count (3 before the first quest) for half a second, then
        // moved them: the panel seemed to come in late)
        static int fewer_mask[MAX_PLACED], fewer_frames[MAX_PLACED];
        static uint64_t seen_frame[MAX_PLACED];
        bool fresh = m && g_present_count > seen_frame[p] + 60;
        if (m) seen_frame[p] = g_present_count;
        int now = atomic_load(&art_mask[p]);
        if (!m || m == now) { fewer_frames[p] = 0; continue; }
        if (fresh || (m & now) == now) fewer_frames[p] = 0;
        else if (m != fewer_mask[p]) { fewer_mask[p] = m, fewer_frames[p] = 1; continue; }
        else if (++fewer_frames[p] < 30) continue;
        {
            atomic_store(&art_mask[p], (uint8_t)m);
            LOG("[bottom-hud] %s: art rows %s%s%s\n", kinds[placed[p].kind].name, m & 1 ? "0" : "", m & 2 ? "1" : "", m & 4 ? "2" : "");
        }
    }
    if (!ensure_images(color, ncolor, depth) || !ensure_slots()) return false;
    vk_full_barrier(cb);
    if (bg_update(cb)) need_full = true;
    static int last_bg = -1;
    if (panels_new || last_bg != (int)g_config.bottom_background || update_palette()) need_full = true;
    panels_new = false, last_bg = (int)g_config.bottom_background;
    if (first) cleared_frame = g_present_count;
    bool full = need_full || (!custom_layout && first);  // (a stock layout: the whole picture each frame, as upstream)
    if (full) {
        need_full = false;
        for (int p = 0; p < MAX_PLACED; p++) panel_frame[p] = 0;
        VkClearColorValue black = {{0, 0, 0, background_alpha()}};
        VkImageSubresourceRange rg = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdClearColorImage(cb, att[0].b.image, VK_IMAGE_LAYOUT_GENERAL, &black, 1, &rg);
        vk_full_barrier(cb);
    }
    bool held[MAX_PLACED] = {false}, redraw[MAX_PLACED] = {false};
    {  // (the panels this pass draws, each once a frame: emptied before its pieces; the rest keep what they showed)
        int cnt[MAX_PLACED] = {0};
        for (int i = 0; i < n; i++)
            if (draws[i].group / 3 < MAX_PLACED && !(placed[draws[i].group / 3].kind == K_PALICO2 && draws[i].group % 3))
                cnt[draws[i].group / 3]++;
        // (the party list: the game leaves the Palicoes' rows out for a moment (an area change) and keeps the hunter's.
        // Fewer pieces than it had: the panel keeps its last picture, for up to 3 s; still fewer after that (a Palico
        // gone), the shorter list)
        for (int p = 0; p < nplaced && p < MAX_PLACED; p++) {
            if (cnt[p] && placed[p].kind == K_STATUS2) {
                // (the status panel: the game leaves a weapon's gauge (the horn's notes) out for a moment at an area
                // change. Without it, the panel keeps its last picture for up to 2 s; still without it after that (another
                // weapon), the panel without it)
                bool weapon = false;
                for (int i = 0; i < n && !weapon; i++) weapon = draws[i].group / 3 == p && status_class(&draws[i]) == 3;
                if (weapon) weapon_frame[p] = g_present_count;
                else if (weapon_frame[p] && g_present_count <= weapon_frame[p] + 120) held[p] = true;
                continue;
            }
            if (!cnt[p] || placed[p].kind != K_PALICO2) continue;
            if (cnt[p] >= most[p] || g_present_count > most_frame[p] + 180) most[p] = cnt[p], most_frame[p] = g_present_count;
            else held[p] = true;
        }
        for (int p = 0; p < nplaced && p < MAX_PLACED && custom_layout; p++)
            if (((cnt[p] && !held[p]) || (first && placed[p].kind == K_DPAD)) && panel_frame[p] != g_present_count) {
                redraw[p] = true;
                panel_frame[p] = g_present_count;
            }
    }
    if (bg_live) {  // (the GPU background under what this pass redraws: the whole picture, or each panel emptied)
        int32_t r[MAX_PLACED + 1][4];
        int nr = 0;
        if (full) r[nr][0] = r[nr][1] = 0, r[nr][2] = (int32_t)img_w, r[nr][3] = (int32_t)img_h, nr++;
        else
            for (int p = 0; p < nplaced && p < MAX_PLACED; p++)
                if (redraw[p] && shown(p, img_w, img_h)) cells_px(p, r[nr++]);
        if (nr) bg_blit(cb, bg_under.image, (const int32_t (*)[4])r, nr), vk_full_barrier(cb);
    }
    VkImageView views[9];
    for (uint32_t i = 0; i < natt; i++) views[i] = att[i].view;
    VkRenderPassBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, .renderPass = rp,
                                .framebuffer = vk_framebuffer(rp, views, natt, img_w, img_h),
                                .renderArea = {{0, 0}, {img_w, img_h}}};
    vkCmdBeginRenderPass(cb, &bi, VK_SUBPASS_CONTENTS_INLINE);
    if (full) draw_panels(cb);
    for (int p = 0; p < nplaced && p < MAX_PLACED; p++)
        if (redraw[p]) draw_panel(cb, p);
    if (g_hudtrace_active)  // (debug, control file "hudtrace": the panel pieces of this pass and the game's scissor of each)
        for (int i = 0; i < n; i++)
            LOG("[bottom-hud] piece %d (panel %d part %d) count %u outline %.0f,%.0f..%.0f,%.0f clip %.0f,%.0f..%.0f,%.0f\n", i,
                draws[i].group / 3, draws[i].group % 3, draws[i].count, draws[i].outline[0], draws[i].outline[1],
                draws[i].outline[2], draws[i].outline[3], draws[i].clip[0], draws[i].clip[1], draws[i].clip[2], draws[i].clip[3]);
    find_map(draws, n);
    log_extents(draws, n);
    {  // (the status panel's sharpness and weapon gauges this pass: status_layout places them)
        float b[2][4] = {{INFINITY, INFINITY, -INFINITY, -INFINITY}, {INFINITY, INFINITY, -INFINITY, -INFINITY}};
        bool any = false;
        for (int i = 0; i < n; i++) {
            if (draws[i].group / 3 >= nplaced || placed[draws[i].group / 3].kind != K_STATUS2 || held[draws[i].group / 3]) continue;
            any = true;
            int c = status_class(&draws[i]);
            if (c < 2) continue;
            const float *o = draws[i].outline;
            float *t = b[c - 2];
            t[0] = fminf(t[0], o[0]), t[1] = fminf(t[1], o[1]), t[2] = fmaxf(t[2], o[2]), t[3] = fmaxf(t[3], o[3]);
        }
        if (any) {
            // (which of them are drawn, their places at full size (measured): as drawn, they scale in as a quest starts,
            // and fitted to the row each frame they grew. None: a weapon without one, a bow or bowgun, the weapon's gauge
            // takes its place)
            static const float sharp_full[4] = {106.0f, 32.0f, 204.0f, 64.0f}, weapon_full[4] = {106.0f, 64.0f, 272.0f, 96.0f};
            if (b[0][2] > b[0][0]) memcpy(sharp_box, sharp_full, sizeof sharp_box);
            else memset(sharp_box, 0, sizeof sharp_box);
            if (b[1][2] > b[1][0]) memcpy(weapon_box, weapon_full, sizeof weapon_box);
            else memset(weapon_box, 0, sizeof weapon_box);
        }
    }
    for (int i = 0; i < n; i++)
        if (draws[i].group / 3 >= MAX_PLACED || !held[draws[i].group / 3]) replay(cb, &draws[i]);
    vkCmdEndRenderPass(cb);
    vk_full_barrier(cb);
    if (bg_live && bg_nrects) bg_blit(cb, bg_over.image, (const int32_t (*)[4])bg_rects, bg_nrects), vk_full_barrier(cb);
    flush_frame = g_present_count;
#ifdef __ANDROID__
    if (bottom_present_active()) return true;  // (the renderer shows the image itself: nothing to copy out)
#endif
    copy_out(cb, seq);
    return true;
}

bool bottom_hud_gpu_picture(VkImage *img, uint32_t *w, uint32_t *h, bool *fresh) {
    if (!natt || !flush_frame || !atomic_load(&last_piece_frame) || bottom_hud_stale()) return false;
    *img = att[0].b.image, *w = img_w, *h = img_h, *fresh = flush_frame == g_present_count;
    return true;
}

// ---- panel side
bool bottom_hud_ready(uint64_t seq) {
    if (!slot[SLOTS - 1].px) return false;
    uint64_t done = vk_completed_seq();
    for (int i = 0; i < SLOTS; i++) {
        uint64_t s = atomic_load(&slot[i].seq);
        if (s != PENDING && s <= done && s > seq) return true;
    }
    return false;
}

bool bottom_hud_take(void (*copy)(const uint32_t *rgba, uint32_t w, uint32_t h, void *ctx), void *ctx, uint64_t *seq) {
    if (!slot[SLOTS - 1].px) return false;
    // (the timeline's value, or on Vulkan 1.1 devices the per-submission fences' count: exec.c, under its own lock)
    uint64_t done = vk_completed_seq(), best_seq = 0;
    int best = -1;
    for (int i = 0; i < SLOTS; i++) {
        uint64_t s = atomic_load(&slot[i].seq);
        if (s != PENDING && s <= done && s > *seq && s > best_seq) best = i, best_seq = s;
    }
    if (best < 0) return false;
    atomic_store(&reading, best);
    if (atomic_load(&slot[best].seq) != best_seq) {
        atomic_store(&reading, -1);
        return false;
    }
    atomic_store(&taken_bg, slot[best].bg);
    vmaInvalidateAllocation(g_vk.vma, slot[best].mem, 0, VK_WHOLE_SIZE);
    copy(slot[best].px, slot[best].w, slot[best].h, ctx);  // (its own size: the panel may have asked for another since)
    atomic_store(&reading, -1);
    *seq = best_seq;
    return true;
}

// ---- touch: a finger on a panel holds what the game takes for that panel's action on a pad. MHXX's taps start a
// Hunter Art, use or change the item, switch the target camera's monster and turn the camera (D-pad panel); MHGU does
// them with the controller, so the panels press the same: ZL + X / A / B for the three Arts (as the game's own Arts list
// shows them), Y to use the item (its sides turn the bar through hle/itembar.c), the right stick's click for the target camera (its icon
// shows R), the right stick toward the finger for the D-pad panel.
static _Atomic uint64_t touch_buttons;

static _Atomic int32_t touch_rx, touch_ry;

void bottom_hud_touch(bool down, uint32_t u, uint32_t v) {
    static bool was_down;  // (a finger that stays down turns the item bar once)
    uint64_t b = 0;
    int32_t rx = 0, ry = 0;
    atomic_store(&touched, -1);
    if (down && atomic_load(&want_w) && nplaced > 0) {
        float s, ox, oy;
        screen_fit(atomic_load(&want_w), atomic_load(&want_h), &s, &ox, &oy);
        float x = ((float)u - ox) / s, y = ((float)v - oy) / s;  // (3DS bottom screen pixels)
        for (int p = 0; p < nplaced; p++) {
            if (!shown(p, atomic_load(&want_w), atomic_load(&want_h))) continue;
            const Kind *k = &kinds[placed[p].kind];
            float x0 = cell_x[placed[p].col], x1 = cell_x[placed[p].col + k->cols], y0 = cell_y[placed[p].row], y1 = cell_y[placed[p].row + k->rows];
            if (x < x0 || x >= x1 || y < y0 || y >= y1) continue;
            float fx = (x - x0) / (x1 - x0), fy = (y - y0) / (y1 - y0);
            // (an arts panel: the place touched among the arts equipped, and the art row there, whose button it presses)
            int n = art_count(p), place = k->nsrc == 3 ? (int)((k->across ? fx : fy) * (float)n) : 0;
            int part = k->nsrc == 3 ? art_row(p, place < n ? place : n - 1) : 0;
            atomic_store(&touched, p * 3 + part);
            static const int art_button[3] = {BTN_X, BTN_A, BTN_B};
            switch (base_kind(placed[p].kind)) {
            case K_ARTS3V:
            case K_ARTS3C:
            case K_ARTS3H: b = 1ull << BTN_ZL | 1ull << art_button[part]; break;
            case K_ITEMBAR:
                // (the sides turn the bar one item per touch, through the wheel's path: hle/itembar.c, with the game's
                // own checks; the middle uses the item, Y as on a pad)
                if (fx < 0.3f || fx > 0.7f) {
                    if (!was_down) itembar_scroll(fx < 0.3f ? -1 : 1);
                } else {
                    b = 1ull << BTN_Y;
                }
                break;
            case K_TARGET: b = 1ull << BTN_RSTICK; break;
            case K_MAP: b = 1ull << BTN_LSTICK; break;  // (MHXX's map panel switches the zoomed and the full map: MHGU's
                                                        // left stick click does the same)
            case K_DPAD: {
                float dx = fx - 0.5f, dy = 0.5f - fy, len = sqrtf(dx * dx + dy * dy);
                if (len > 0.05f) rx = (int32_t)(dx / len * 32767.0f), ry = (int32_t)(dy / len * 32767.0f);
                break;
            }
            default: break;  // (status, palico: shown only)
            }
        }
    }
    was_down = down;
    atomic_store(&touch_buttons, b);
    atomic_store(&touch_rx, rx);
    atomic_store(&touch_ry, ry);
}

void bottom_hud_touch_input(uint64_t *buttons, int32_t *rx, int32_t *ry) {
    *buttons |= atomic_load(&touch_buttons);
    int32_t x = atomic_load(&touch_rx), y = atomic_load(&touch_ry);
    if (x || y) *rx = x, *ry = y;
}

// ---- test mode: no panel, the picture saved every 2 s
static const uint32_t *test_wallpaper;
static bool ctx_in_quest;  // (the picture being saved is a quest picture: its panels kept)
static void save_copy(const uint32_t *rgba, uint32_t w, uint32_t h, void *ctx) {
    uint32_t *px = malloc((size_t)w * h * 4);  // (with the wallpaper where the picture is transparent, as the panel shows it)
    if (!px) return;
    for (uint32_t v = 0; v < h; v++)
        for (uint32_t u = 0; u < w; u++) {
            size_t i = (size_t)v * w + u;
            px[i] = test_wallpaper && (!ctx_in_quest || !bottom_hud_covers(u, v, w, h)) ? test_wallpaper[i] : rgba[i] | 0xff000000u;
        }
    vk_save_png((const char *)ctx, (const uint8_t *)px, w, h);
    free(px);
}

static void *test_thread(void *arg) {
    (void)arg;
    uint64_t seq = 0;
    uint32_t w = atomic_load(&want_w), h = atomic_load(&want_h);
    bool changed;
    test_wallpaper = second_display_wallpaper(w, h, &changed);
    uint32_t *empty = malloc((size_t)w * h * 4);  // (what the panel shows before a quest: saved once)
    if (empty) {
        bottom_hud_empty_picture(empty, w, h, false);
        ctx_in_quest = false;
        save_copy(empty, w, h, "shots/bottom_empty.png");
        free(empty);
    }
    for (int n = 0;; ) {
        struct timespec t = {2, 0};
        nanosleep(&t, NULL);
        char path[64];
        snprintf(path, sizeof path, "shots/bottom_%03d.png", n);
        test_wallpaper = second_display_wallpaper(w, h, &changed);  // (as the panel thread: each in turn when chosen)
        ctx_in_quest = true;
        if (bottom_hud_take(save_copy, path, &seq)) n++;
        else if ((seq && bottom_hud_stale()) || (changed && !seq)) {
            // (as the panel thread: the empty panels once out of the quest, and again when the background changes)
            uint32_t w = atomic_load(&want_w), h = atomic_load(&want_h);
            uint32_t *px = malloc((size_t)w * h * 4);
            if (px) {
                bottom_hud_empty_picture(px, w, h, false);
                ctx_in_quest = false;
                save_copy(px, w, h, path);
                free(px);
                n++;
            }
        }
    }
    return NULL;
}

bool bottom_hud_test_init(void) {
    const char *e = getenv("MHGU_BOTTOM_HUD_TEST");
    uint32_t w, h;
    if (!e || sscanf(e, "%ux%u", &w, &h) != 2 || !w || !h || w > 16384 || h > 16384) return false;  // (w * h * 4 fits)
    bottom_hud_set_size(w, h);
    g_bottom_hud_on = true;
    pthread_t th;
    pthread_create(&th, NULL, test_thread, NULL);
    pthread_detach(th);
    LOG("[bottom-hud] test: %ux%u without a panel, saved in shots/\n", w, h);
    return true;
}
#endif
