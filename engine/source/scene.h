// Scene state (Ren'Py "master" layer) + stereo rendering + transitions
#pragma once
#include <citro2d.h>
#include "script.h"

#define MAX_SHOWN 24

typedef struct {
    int32_t tag;      // string id
    int img;          // image index
    float xpos, xanchor, ypos, yanchor;  // fractions
    int zorder;
    u64 shown_at;     // for animations (ms)
    float zoom, alpha;
    int atl;          // ATL program or -1
    u64 atl_start;
} Shown;

typedef struct {
    Shown items[MAX_SHOWN];
    int n;
} SceneState;

void scene_init(const Script *s, const char *data_root);
void scene_exit(void);

void scene_clear(SceneState *st);
void scene_show(SceneState *st, int32_t tag, int img, const int32_t pos[4], int32_t behind, int zorder, int atl);
void scene_hide(SceneState *st, int32_t tag);
const Shown *scene_find(const SceneState *st, int32_t tag);
void scene_preload(const SceneState *st);

// global render params
extern int g_sprite_time;  // 0 day, 1 sunset, 2 night, 3 prolog

// transitions
void scene_begin_transition(const SceneState *old_state, int trans);
bool scene_transition_active(void);
void scene_finish_transition(void);

// draw the given state into the current C2D scene for one eye (-1/0/+1)
void scene_draw_eye(C3D_RenderTarget *target, const SceneState *st, float eye, float slider);

void scene_cache_tick(void);

// draw (a crop of) a texture; coords in original 1920x1080-space px, k = screen px per original px
void scene_draw_tex(int32_t path, float gx1, float gy1, float gx2, float gy2,
                    float sx, float sy, float k, float alpha);
float scene_x0(void);
// read ahead: load the textures of img if missing (at most one file per call; true when it read one)
bool scene_prefetch(int img, int depth);
typedef struct { u32 prefetched, on_demand, total_ms, max_ms; } TexStats;
extern TexStats g_texstats;

// raw texture access (cached), full-screen draw of an image definition, underlay hook
const C2D_Image *scene_tex(int32_t path);
void scene_draw_image_full(int img, float eye, float slider);
void scene_set_underlay(void (*fn)(float eye, float slider));
void scene_set_font(C2D_Font font, C2D_TextBuf buf);
