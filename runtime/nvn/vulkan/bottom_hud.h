// The second display's picture from the game's own HUD: bottom_hud.c.
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <vulkan/vulkan.h>
#include "../../config.h"  // (MHGU_DUAL_SCREEN: Android builds)

#ifdef MHGU_DUAL_SCREEN
// On while the bottom image is made: the panel is showing (second_display.c) or MHGU_BOTTOM_HUD_TEST is set. All the
// frame path reads, so that with the feature off a draw costs one load and one branch not taken.
extern volatile bool g_bottom_hud_on;

// Where a HUD piece goes on the bottom screen ([Dual Screen] Panels), from its layer and its place on the 1280x720
// canvas (the translation of its model matrix), or -1: it stays on the top screen only.
int bottom_hud_group(float z, float x, float y);
#define BOTTOM_DROP (-2)  // (bottom_hud_group: a piece drawn on neither screen)
// The title screen is showing (its PRESS (A) drawn lately); the panel thread says whether MHXX's prompt art loaded.
bool bottom_hud_title(void);
// The scene the game shows now ([Dual Screen] SceneWallpapers: second_display.c).
enum { SCENE_TITLE, SCENE_LOADING, SCENE_RESULTS, SCENE_QUEST, SCENE_VILLAGE, SCENE_QUEST_SELECT, SCENE_STARTUP, SCENES };
int bottom_hud_scene(void);
// What the panel thread's picture depends on of the game's state (the scene, the title, the panels gone stale): the
// renderer wakes the panel thread when it changes (bottom_present.c).
uint32_t bottom_hud_state_key(void);
void bottom_hud_set_press_art(bool loaded);

// One HUD draw of a group, as exec.c issued it in the game's pass: drawn again into the bottom image when that pass ends.
// The buffers and descriptor sets are the pass' own (transient memory of the same submission).
typedef struct {
    int group;
    VkPipeline pipe;
    VkPipelineLayout layout;
    VkDescriptorSet sets[2];
    uint32_t vb_mask;  // vertex streams bound (bit per binding)
    VkBuffer vb[17];
    VkDeviceSize vo[17];
    bool indexed;
    VkBuffer ib;
    VkDeviceSize io;
    VkIndexType it;
    uint32_t count, inst, first, base_inst;
    int32_t base_vertex;
    float blend[4];
    float outline[4];  // the piece itself on the canvas (x0, y0, x1, y1, from its vertices; all 0: unknown)
    float clip[4];  // the game's scissor for it, on the 1280x720 canvas (x0, y0, x1, y1): the parts of a big picture
                    // the game keeps out of sight (the zoomed minimap) stay out on the panel too
} BottomDraw;
void bottom_hud_record(const BottomDraw *d);
// Is a piece of this outline (on the canvas, x0 y0 x1 y1; all 0 unknown) one of the group's, not an effect drawn over
// the screen whose place happens to fall in it? False: it is drawn on the top screen as the game drew it.
bool bottom_hud_accepts(int group, const float outline[4]);
// A piece whose outline is not known (its vertices in a format not read): logged once per place, kind and format; taken by
// its place unless MHGU_BOTTOM_UNKNOWN=0 (then drawn on the top screen).
bool bottom_hud_is_status(int group);  // (a piece of the status panel: bottom_mirror_cap)
bool bottom_hud_unknown(int group, float z, float x, float y, int fmt, uint32_t count);
// At the end of a pass while the bottom screen is off: the pass' recorded draws dropped (their buffers and descriptor
// sets are that submission's own and must never be replayed in a later one).
void bottom_hud_discard(void);

// At the end of the game's pass (outside it): the recorded draws into the bottom image, through a pass of the same
// attachment formats, then a copy into host memory for the panel. seq: the submission this command buffer goes out as.
// True when it drew (the command buffer's bound state is then its own).
bool bottom_hud_flush(VkCommandBuffer cb, VkRenderPass rp, const VkFormat *color, uint32_t ncolor, VkFormat depth,
                      uint32_t samples, uint64_t seq);

// Panel thread: the size of the upright picture (the panel's mode, turned; on PC the window's, which the player can
// resize): the game makes its images at its next flush, and again whenever it changes. A picture of the last size can
// still come from bottom_hud_take for a frame or two after.
void bottom_hud_set_size(uint32_t w, uint32_t h);
// Panel thread: is upright pixel u, v of a w x h picture on a placed panel (the rest shows the wallpaper)?
bool bottom_hud_covers(uint32_t u, uint32_t v, uint32_t w, uint32_t h);
// Panel thread: no panel piece drawn for a while (out of the quest): time to show the empty panels.
bool bottom_hud_stale(void);
// Panel thread: the bottom screen's background, with the panels empty on it when panels is set, into an RGBA picture of
// w x h (upright), on the CPU.
void bottom_hud_empty_picture(uint32_t *px, uint32_t w, uint32_t h, bool panels);
// Panel thread, [Dual Screen] PanelBorders = MHXX: whether its art loaded (without it the panels are drawn as Simple); a
// count that changes when the panels are placed again; the boxes' fill colours as the picture has them; MHXX's board and
// frames into ov (w x h), each pixel's alpha one of these: how it goes over the game's picture (second_display.c).
#define MHXX_ALWAYS 0xff000000u
#define MHXX_ON_FILL 0x80000000u
#define MHXX_ON_ART_FILL 0x40000000u
void bottom_hud_set_mhxx_art(bool loaded);
uint32_t bottom_hud_layout_gen(void);
void bottom_hud_fills(uint32_t *pad, uint32_t *art);
void bottom_hud_mhxx_picture(uint32_t *ov, uint32_t w, uint32_t h, const uint32_t *art, uint32_t aw);
// The panels' background on the GPU (panel thread, second_display.c): under (w x h RGBA: the panels' fills and frames,
// the background round them), drawn before a panel's HUD pieces in place of its rectangles; over (w x h: the wallpaper
// round the panels, MHXX's board), put over the picture after them where rects (x0, y0, x1, y1, nrects of them) say.
// Ownership of the three passes to bottom_hud.c (free()d). under NULL: none, the panel thread lays them as before.
// Returns the background's number: a picture made on it (bottom_hud_taken_bg, in bottom_hud_take's copy) needs nothing
// laid over it.
// panels_same: only the wallpaper round the panels changed since the last (they keep what they show).
uint32_t bottom_hud_set_background(uint32_t *under, uint32_t *over, int32_t (*rects)[4], int nrects, uint32_t w, uint32_t h,
                                   bool panels_same);
uint32_t bottom_hud_taken_bg(void);
// Renderer: the HUD image while the game draws the panels (not stale), *fresh: a HUD pass drew it this frame. False:
// out of a quest (the panel thread's picture shows).
bool bottom_hud_gpu_picture(VkImage *img, uint32_t *w, uint32_t *h, bool *fresh);
// ---- bottom_present.c (Android): the renderer's own swapchain on the bottom screen
bool bottom_present_wanted(void);  // (on, and not given up: the panel thread hands its pictures over, never draws)
// The panel thread's picture (the scene's wallpaper, in town) on the GPU, uploaded if it changed: the quest card's
// background (bottom_hud.c). Render thread.
bool bottom_present_wallpaper(VkCommandBuffer cb, VkImage *img, uint32_t *w, uint32_t *h);
bool bottom_present_active(void);  // (a swapchain is up: the HUD image isn't copied out for the panel thread)
void bottom_present_picture(const uint32_t *px, uint32_t w, uint32_t h);  // panel thread: its picture (out of a quest)
// The loading picture at its whole width (h tall, the window's height; kept by the caller): while the scene is loading
// the renderer shows it scrolled with the top screen's backdrop, at bottom_hud_loading_scroll. NULL: none (shown still).
void bottom_present_scroll_picture(const uint32_t *px, uint32_t w, uint32_t h);
float bottom_hud_loading_scroll(void);  // (how far the top screen's loading backdrop has moved left, on the game's 1280 x 720)
void bottom_present_record(VkCommandBuffer cb);  // device.c frame_end, before its submit
void bottom_present_present(void);               // after its present
// Panel thread: is a game picture newer than seq ready for bottom_hud_take?
bool bottom_hud_ready(uint64_t seq);
// The panel's picture size (bottom_hud_set_size's), 0 before the first.
void bottom_hud_size(uint32_t *w, uint32_t *h);
// Test mode (MHGU_BOTTOM_HUD_TEST): on without a panel; false when the variable is not set.
bool bottom_hud_test_init(void);
// Panel thread: the newest finished picture newer than *seq, handed to copy (RGBA8, w x h, upright) while it is held.
// False: none. Never waits.
bool bottom_hud_take(void (*copy)(const uint32_t *rgba, uint32_t w, uint32_t h, void *ctx), void *ctx, uint64_t *seq);
// Touch thread: the finger on the panel, in upright picture pixels (down false: lifted). Holds that panel's action.
void bottom_hud_touch(bool down, uint32_t u, uint32_t v);
// Input loop, each update: the touched panel's buttons added, its right stick in place of the pad's when it has one.
void bottom_hud_touch_input(uint64_t *buttons, int32_t *rx, int32_t *ry);
#endif
