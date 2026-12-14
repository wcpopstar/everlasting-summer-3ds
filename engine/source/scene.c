#include "scene.h"

#include <math.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

extern void cards_log(const char *fmt, ...);  // main.c debug log

#define SCALE (240.0f / 1080.0f)
#define GAME_W 1920.0f
#define GAME_H 1080.0f
#define X0 ((400.0f - GAME_W * SCALE) * 0.5f)
#define MAX_SHIFT 7.0f  // px for depth 1.0 at full 3D slider

int g_sprite_time = 0;

static const Script *S;
static char g_root[64];

// ------------------------------------------------------------------ textures
typedef struct {
    int32_t path;  // string id, -1 = empty slot
    C2D_SpriteSheet sheet;
    C2D_Image img;
    u32 bytes;
    u64 last_used;
} TexEntry;

#define TEX_SLOTS 96
#define TEX_BUDGET (18u * 1024u * 1024u)
static TexEntry g_tex[TEX_SLOTS];
static u32 g_tex_bytes;
static u64 g_frame;
TexStats g_texstats;
static bool g_prefetching;
static u8 *g_filebuf;
static size_t g_filebuf_cap;

// the whole .t3x in one read: the SD card is slow with the many small reads of the stdio loader
static C2D_SpriteSheet sheet_load(const char *full)
{
    FILE *f = fopen(full, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n <= 0) { fclose(f); return NULL; }
    if ((size_t)n > g_filebuf_cap) {
        u8 *nb = realloc(g_filebuf, n);
        if (!nb) { fclose(f); return C2D_SpriteSheetLoad(full); }
        g_filebuf = nb;
        g_filebuf_cap = n;
    }
    size_t got = fread(g_filebuf, 1, n, f);
    fclose(f);
    if (got != (size_t)n) return NULL;
    return C2D_SpriteSheetLoadFromMem(g_filebuf, n);
}

static void tex_free(TexEntry *e)
{
    if (e->path >= 0 && e->sheet) {
        C2D_SpriteSheetFree(e->sheet);
        g_tex_bytes -= e->bytes;
    }
    e->path = -1;
    e->sheet = NULL;
}

static void tex_evict(u32 need)
{
    while (g_tex_bytes + need > TEX_BUDGET) {
        TexEntry *old = NULL;
        for (int i = 0; i < TEX_SLOTS; i++)
            if (g_tex[i].path >= 0 && g_tex[i].last_used + 1 < g_frame &&
                (!old || g_tex[i].last_used < old->last_used))
                old = &g_tex[i];
        if (!old) break;
        tex_free(old);
    }
}

static const C2D_Image *tex_get(int32_t path)
{
    TexEntry *free_slot = NULL;
    for (int i = 0; i < TEX_SLOTS; i++) {
        if (g_tex[i].path == path) {
            g_tex[i].last_used = g_frame;
            return g_tex[i].sheet ? &g_tex[i].img : NULL;
        }
        if (g_tex[i].path < 0 && !free_slot) free_slot = &g_tex[i];
    }
    if (!free_slot) {  // evict the LRU slot, never one the GPU may still be drawing from
        for (int i = 0; i < TEX_SLOTS; i++)
            if (g_tex[i].last_used + 1 < g_frame && (!free_slot || g_tex[i].last_used < free_slot->last_used))
                free_slot = &g_tex[i];
        if (!free_slot) return NULL;
        tex_free(free_slot);
    }
    char full[256];
    snprintf(full, sizeof full, "%s/%s", g_root, script_str(S, path));
    tex_evict(512 * 256 * 4);
    u64 t0 = svcGetSystemTick();
    C2D_SpriteSheet sh = sheet_load(full);
    if (!sh) {  // maybe out of linear memory: drop everything the GPU is not using and retry
        tex_evict(TEX_BUDGET);
        sh = sheet_load(full);
    }
    u32 ms = (u32)((svcGetSystemTick() - t0) / CPU_TICKS_PER_MSEC);
    if (sh) {
        if (g_prefetching) g_texstats.prefetched++;
        else g_texstats.on_demand++;
        g_texstats.total_ms += ms;
        if (ms > g_texstats.max_ms) g_texstats.max_ms = ms;
    }
    if (!sh) {
        FILE *probe = fopen(full, "rb");
        if (probe) {  // file is there, memory is not: leave the slot free and retry later
            fclose(probe);
            return NULL;
        }
        cards_log("ERROR missing texture %s\n", full);  // remember the miss so we don't hit the SD every frame
        free_slot->path = path;
        free_slot->sheet = NULL;
        free_slot->last_used = g_frame;
        return NULL;
    }
    free_slot->path = path;
    free_slot->sheet = sh;
    free_slot->last_used = g_frame;
    free_slot->img = C2D_SpriteSheetGetImage(sh, 0);
    const C3D_Tex *t = free_slot->img.tex;
    free_slot->bytes = t->size;
    g_tex_bytes += t->size;
    return &free_slot->img;
}

void scene_cache_tick(void) { g_frame++; }

// textures of an image that are not loaded yet: loads at most one (true when it did), keeps the rest warm
static bool tex_prefetch(int32_t path)
{
    for (int i = 0; i < TEX_SLOTS; i++)
        if (g_tex[i].path == path) {
            g_tex[i].last_used = g_frame;
            return false;
        }
    g_prefetching = true;
    tex_get(path);
    g_prefetching = false;
    return true;
}

bool scene_prefetch(int img, int depth)
{
    if (img < 0 || img >= S->nimages || depth > 2) return false;
    const ImageDef *im = &S->images[img];
    switch (im->kind) {
    case IMG_FILES:
        for (int l = 0; l < im->nlayers; l++)
            if (tex_prefetch(im->layers[l].path)) return true;
        return false;
    case IMG_ANIM:
        for (int f = 0; f < im->nframes; f++)
            if (scene_prefetch(im->frames[f * 2], depth + 1)) return true;
        return false;
    case IMG_ATL:
        for (int f = 0; f < im->nframes; f++)
            if (scene_prefetch(im->frames[f * 4], depth + 1)) return true;
        return false;
    default: return false;
    }
}

// ------------------------------------------------------------------ transitions
static C3D_Tex g_snap_tex[2];
static C3D_RenderTarget *g_snap_rt[2];
static const Tex3DS_SubTexture g_snap_sub = {400, 240, 0.0f, 1.0f, 400.0f / 512.0f, 1.0f - 240.0f / 256.0f};
static int g_trans = -1;
static u64 g_trans_start;
static bool g_snap_valid;

void scene_init(const Script *s, const char *data_root)
{
    S = s;
    snprintf(g_root, sizeof g_root, "%s", data_root);
    for (int i = 0; i < TEX_SLOTS; i++) g_tex[i].path = -1;
    for (int i = 0; i < 2; i++) {
        C3D_TexInitVRAM(&g_snap_tex[i], 512, 256, GPU_RGBA8);
        g_snap_rt[i] = C3D_RenderTargetCreateFromTex(&g_snap_tex[i], GPU_TEXFACE_2D, 0, -1);
    }
}

void scene_exit(void)
{
    for (int i = 0; i < TEX_SLOTS; i++) tex_free(&g_tex[i]);
    for (int i = 0; i < 2; i++) {
        C3D_RenderTargetDelete(g_snap_rt[i]);
        C3D_TexDelete(&g_snap_tex[i]);
    }
}

// ------------------------------------------------------------------ state
void scene_clear(SceneState *st) { st->n = 0; }

const Shown *scene_find(const SceneState *st, int32_t tag)
{
    for (int i = 0; i < st->n; i++)
        if (st->items[i].tag == tag) return &st->items[i];
    return NULL;
}

void scene_hide(SceneState *st, int32_t tag)
{
    for (int i = 0; i < st->n; i++)
        if (st->items[i].tag == tag) {
            memmove(&st->items[i], &st->items[i + 1], (st->n - i - 1) * sizeof(Shown));
            st->n--;
            return;
        }
}

// ------------------------------------------------------------------ ATL keyframes
enum { AP_XPOS, AP_YPOS, AP_XANCHOR, AP_YANCHOR, AP_ZOOM, AP_ALPHA, AP_N };

static float warp(int w, float k)
{
    switch (w) {
    case 2: return 0.5f - cosf(k * (float)M_PI) * 0.5f;           // ease
    case 3: return cosf((1.0f - k) * (float)M_PI * 0.5f);          // easein
    case 4: return 1.0f - cosf(k * (float)M_PI * 0.5f);            // easeout
    default: return k;                                             // linear
    }
}

static float atl_conv(int pid, int px, int val, float w, float h)
{
    if (!px) return val / 10000.0f;
    switch (pid) {
    case AP_XPOS: return val / GAME_W;
    case AP_YPOS: return val / GAME_H;
    case AP_XANCHOR: return w > 0 ? val / w : 0;
    case AP_YANCHOR: return h > 0 ? val / h : 0;
    default: return (float)val;
    }
}

static void atl_track(const int32_t *p, int len, float t, float *v, float w, float h)
{
    const int32_t *end = p + len, *q = p;
    float rem = t, cycle = 0;
    int reps = 0;
    for (int guard = 0; q < end && guard < 4096; guard++) {
        int op = *q++;
        if (op == 0) {
            int wid = q[0], dur = q[1], np = q[2];
            const int32_t *pp = q + 3;
            q += 3 + np * 3;
            if (wid == 5) {  // pause
                if (rem < dur) return;
                rem -= dur;
                cycle += dur;
                continue;
            }
            float k = (wid == 0 || dur <= 0) ? 1.0f : (rem >= dur ? 1.0f : rem / dur);
            float wk = warp(wid, k);
            for (int i = 0; i < np; i++) {
                int pid = pp[i * 3];
                if (pid < 0 || pid >= AP_N) continue;
                float target = atl_conv(pid, pp[i * 3 + 1], pp[i * 3 + 2], w, h);
                v[pid] += (target - v[pid]) * wk;
            }
            if (wid != 0 && dur > 0) {
                if (rem < dur) return;
                rem -= dur;
                cycle += dur;
            }
        } else if (op == 1) {
            int cnt = *q++;
            if (cycle <= 0) return;
            reps++;
            if (cnt >= 0 && reps >= cnt) continue;
            if (cnt < 0) rem = fmodf(rem, cycle);
            q = p;
            cycle = 0;
        } else {
            return;
        }
    }
}

// v: xpos, ypos, xanchor, yanchor, zoom, alpha (in: base values, out: animated)
static void atl_apply(int prog, float t, float w, float h, float *v)
{
    if (prog < 0 || prog >= S->natl) return;
    const int32_t *p = S->atl[prog];
    int ntracks = *p++;
    for (int i = 0; i < ntracks; i++) {
        int len = *p++;
        atl_track(p, len, t, v, w, h);
        p += len;
    }
}

static C2D_Font g_font;
static C2D_TextBuf g_tbuf;
#define FONT_PX 22.0f  // sdmc:/es3ds/font.bcfnt glyph size

static void text_parse(const ImageDef *im, C2D_Text *t, float *scale)
{
    C2D_TextFontParse(t, g_font, g_tbuf, script_str(S, im->color));
    C2D_TextOptimize(t);
    *scale = im->w * SCALE / FONT_PX;
}

static void image_size(const ImageDef *im, float *w, float *h)
{
    if (im->kind == IMG_TEXT && g_tbuf) {
        C2D_Text t;
        float sc;
        text_parse(im, &t, &sc);
        C2D_TextGetDimensions(&t, sc, sc, w, h);
        *w /= SCALE;
        *h /= SCALE;
        return;
    }
    *w = im->w;
    *h = im->h;
    if ((*w <= 0 || *h <= 0) && im->kind == IMG_FILES && im->nlayers > 0) {
        const C2D_Image *first = tex_get(im->layers[0].path);
        if (first) {
            *w = first->subtex->width / SCALE;
            *h = first->subtex->height / SCALE;
        }
    }
}

static int resolve_frame(int img, u64 shown_at, u64 now);

// current (animated) placement of a shown item
static void shown_state(const Shown *it, u64 now, float *v)
{
    v[AP_XPOS] = it->xpos;
    v[AP_YPOS] = it->ypos;
    v[AP_XANCHOR] = it->xanchor;
    v[AP_YANCHOR] = it->yanchor;
    v[AP_ZOOM] = it->zoom;
    v[AP_ALPHA] = it->alpha;
    if (it->atl < 0) return;
    float w = 0, h = 0;
    int img = resolve_frame(it->img, it->shown_at, now);
    if (img >= 0 && img < S->nimages) image_size(&S->images[img], &w, &h);
    atl_apply(it->atl, (float)(now - it->atl_start), w, h, v);
}

static void bake(Shown *o, u64 now)
{
    if (o->atl < 0) return;
    float v[AP_N];
    shown_state(o, now, v);
    o->xpos = v[AP_XPOS];
    o->ypos = v[AP_YPOS];
    o->xanchor = v[AP_XANCHOR];
    o->yanchor = v[AP_YANCHOR];
    o->zoom = v[AP_ZOOM];
    o->alpha = v[AP_ALPHA];
    o->atl = -1;
}

void scene_show(SceneState *st, int32_t tag, int img, const int32_t pos[4], int32_t behind, int zorder, int atl)
{
    u64 now = osGetTime();
    Shown nw = {.tag = tag, .img = img, .xpos = 0.5f, .xanchor = 0.5f, .ypos = 1.0f, .yanchor = 1.0f,
                .zorder = zorder, .shown_at = now, .zoom = 1.0f, .alpha = 1.0f, .atl = atl, .atl_start = now};
    bool keep = pos[0] == POS_KEEP && pos[1] == POS_KEEP && pos[2] == POS_KEEP && pos[3] == POS_KEEP;
    for (int i = 0; i < st->n; i++) {
        if (st->items[i].tag != tag) continue;
        Shown *o = &st->items[i];
        if (o->img != img) o->shown_at = now;
        o->img = img;
        if (atl >= 0 || !keep) {
            bake(o, now);  // new motion starts from where the old one is now
            if (!keep && atl < 0) o->zoom = o->alpha = 1.0f;
        }
        if (pos[0] != POS_KEEP) o->xpos = pos[0] / 1000.0f;
        if (pos[1] != POS_KEEP) o->xanchor = pos[1] / 1000.0f;
        if (pos[2] != POS_KEEP) o->ypos = pos[2] / 1000.0f;
        if (pos[3] != POS_KEEP) o->yanchor = pos[3] / 1000.0f;
        if (atl >= 0) {
            o->atl = atl;
            o->atl_start = now;
        }
        return;
    }
    if (atl >= 0)  // Ren'Py: a new ATLTransform skips default_transform -> unset props are 0
        nw.xpos = nw.xanchor = nw.ypos = nw.yanchor = 0.0f;
    if (pos[0] != POS_KEEP) nw.xpos = pos[0] / 1000.0f;
    if (pos[1] != POS_KEEP) nw.xanchor = pos[1] / 1000.0f;
    if (pos[2] != POS_KEEP) nw.ypos = pos[2] / 1000.0f;
    if (pos[3] != POS_KEEP) nw.yanchor = pos[3] / 1000.0f;
    if (st->n >= MAX_SHOWN) return;
    int at = st->n;
    if (behind >= 0) {
        for (int i = 0; i < st->n; i++)
            if (st->items[i].tag == behind) { at = i; break; }
    } else {
        while (at > 0 && st->items[at - 1].zorder > zorder) at--;
    }
    memmove(&st->items[at + 1], &st->items[at], (st->n - at) * sizeof(Shown));
    st->items[at] = nw;
    st->n++;
}

static int resolve_frame(int img, u64 t0, u64 now)
{
    for (int depth = 0; depth < 4 && img >= 0 && img < S->nimages && S->images[img].kind == IMG_ANIM; depth++) {
        const ImageDef *im = &S->images[img];
        if (im->nframes <= 0) return -1;
        u32 total = 0;
        for (int i = 0; i < im->nframes; i++) total += im->frames[i * 2 + 1];
        u32 t = (u32)(now - t0);
        if (total == 0) return im->frames[0];
        if (im->repeat) t %= total;
        int f = im->nframes - 1;
        u32 acc = 0;
        for (int i = 0; i < im->nframes; i++) {
            acc += im->frames[i * 2 + 1];
            if (t < acc) { f = i; break; }
        }
        img = im->frames[f * 2];
    }
    return img;
}

void scene_preload(const SceneState *st)
{
    for (int i = 0; i < st->n; i++) {
        int img = resolve_frame(st->items[i].img, st->items[i].shown_at, osGetTime());
        if (img < 0 || img >= S->nimages) continue;
        const ImageDef *im = &S->images[img];
        if (im->kind == IMG_FILES)
            for (int l = 0; l < im->nlayers; l++) tex_get(im->layers[l].path);
    }
}

// ------------------------------------------------------------------ drawing
static float depth_for(const ImageDef *im, float w)
{
    if (im->kind == IMG_SOLID) return 1.0f;
    if (w >= 1800.0f) return 1.0f;      // backgrounds / CG
    if (w >= 1000.0f) return 0.15f;     // close sprites
    if (w >= 800.0f) return 0.35f;      // normal sprites
    if (w >= 600.0f) return 0.55f;      // far sprites
    return 0.8f;                        // small props
}

// procedural snow: 3 depth bands, nearer flakes are bigger, faster and pop out more
static void draw_snow(const Shown *it, int density, float eye, float slider, float alpha)
{
    int n = density > 1 ? 150 : 70;
    float t = (osGetTime() - it->shown_at) / 1000.0f;
    for (int i = 0; i < n; i++) {
        u32 h = (u32)i * 2654435761u;
        float rx = (h & 0xFFFF) / 65535.0f, ry = ((h >> 16) & 0xFFFF) / 65535.0f;
        int band = i % 3;                       // 0 far, 1 mid, 2 near
        float speed = (density > 1 ? 55.0f : 30.0f) * (0.6f + 0.5f * band);
        float size = 0.8f + 0.7f * band;
        float depth = band == 0 ? 0.9f : band == 1 ? 0.3f : -0.4f;  // <0: in front of screen
        float y = fmodf(ry * 260.0f + t * speed, 260.0f) - 10.0f;
        float x = fmodf(rx * 440.0f + sinf(t * 0.8f + i) * 6.0f + t * 8.0f * (band + 1), 440.0f) - 20.0f;
        x += eye * depth * slider * MAX_SHIFT;
        u8 a = (u8)((150 + 40 * band) * alpha);
        C2D_DrawCircleSolid(x, y, 0.55f, size, C2D_Color32(255, 255, 255, a));
    }
}

static void draw_item(const Shown *it, float eye, float slider, float alpha, float dy)
{
    u64 now = osGetTime();
    int img = resolve_frame(it->img, it->shown_at, now);
    if (img < 0 || img >= S->nimages) return;
    const ImageDef *im = &S->images[img];
    float v[AP_N];
    shown_state(it, now, v);
    alpha *= v[AP_ALPHA] < 0 ? 0 : v[AP_ALPHA] > 1 ? 1 : v[AP_ALPHA];
    if (im->kind == IMG_ATL) {  // timed groups of children (blink/unblink), full-screen space
        u64 t = now - it->shown_at;
        for (int e = 0; e < im->nframes; e++) {
            const int32_t *en = im->frames + e * 4;
            if (t < (u64)en[2] || (en[3] >= 0 && t >= (u64)en[3])) continue;
            Shown c = {.tag = -1, .img = en[0], .xpos = 0, .xanchor = 0, .ypos = 0, .yanchor = 0,
                       .shown_at = it->shown_at + en[2], .zoom = 1.0f, .alpha = 1.0f,
                       .atl = en[1], .atl_start = it->shown_at + en[2]};
            draw_item(&c, eye, slider, alpha, dy);
        }
        return;
    }
    if (im->kind == IMG_SOLID) {
        u32 c = im->color;
        u8 a = (u8)((c & 0xFF) * alpha);
        C2D_DrawRectSolid(0, 0, 0.5f, 400, 240, C2D_Color32(c >> 24, (c >> 16) & 0xFF, (c >> 8) & 0xFF, a));
        return;
    }
    if (im->kind == IMG_TEXT) {  // ParameterizedText: drawn at the screen plane
        C2D_Text t;
        float sc, w, h, zoom = v[AP_ZOOM] > 0.01f ? v[AP_ZOOM] : 0.01f;
        if (!g_tbuf) return;
        text_parse(im, &t, &sc);
        sc *= zoom;
        C2D_TextGetDimensions(&t, sc, sc, &w, &h);
        float x = X0 + v[AP_XPOS] * GAME_W * SCALE - v[AP_XANCHOR] * w;
        float y = v[AP_YPOS] * GAME_H * SCALE - v[AP_YANCHOR] * h + dy;
        u32 c = im->tint[0], sh = im->tint[1];
        if (sh)
            C2D_DrawText(&t, C2D_WithColor, x + 1, y + 1, 0.5f, sc, sc,
                         C2D_Color32(sh >> 24, (sh >> 16) & 0xFF, (sh >> 8) & 0xFF, (u8)((sh & 0xFF) * alpha)));
        C2D_DrawText(&t, C2D_WithColor, x, y, 0.5f, sc, sc,
                     C2D_Color32(c >> 24, (c >> 16) & 0xFF, (c >> 8) & 0xFF, (u8)((c & 0xFF) * alpha)));
        return;
    }
    if (im->kind == IMG_SNOW) {
        draw_snow(it, im->color, eye, slider, alpha);
        return;
    }
    if (im->kind != IMG_FILES || im->nlayers == 0) return;

    // size in game space: composite size, else first layer's texture size
    const C2D_Image *first = tex_get(im->layers[0].path);
    float w, h, zoom = v[AP_ZOOM] > 0.01f ? v[AP_ZOOM] : 0.01f;
    image_size(im, &w, &h);
    float gx = v[AP_XPOS] * GAME_W - v[AP_XANCHOR] * w * zoom;
    float gy = v[AP_YPOS] * GAME_H - v[AP_YANCHOR] * h * zoom;
    float shift = eye * depth_for(im, w) * slider * MAX_SHIFT;

    u32 t = im->tint[g_sprite_time & 3];
    C2D_ImageTint tint;
    C2D_PlainImageTint(&tint, C2D_Color32((t >> 16) & 0xFF, (t >> 8) & 0xFF, t & 0xFF, (u8)(255 * alpha)), 1.0f);
    C2D_SetTintMode(im->gray ? C2D_TintLuma : C2D_TintMult);

    for (int l = 0; l < im->nlayers; l++) {
        const C2D_Image *ti = l == 0 ? first : tex_get(im->layers[l].path);
        if (!ti) continue;
        float x = X0 + (gx + im->layers[l].x * zoom) * SCALE + shift;
        float y = (gy + im->layers[l].y * zoom) * SCALE + dy;
        if (zoom == 1.0f)
            C2D_DrawImageAt(*ti, roundf(x), roundf(y), 0.5f, &tint, 1.0f, 1.0f);
        else
            C2D_DrawImageAt(*ti, x, y, 0.5f, &tint, zoom, zoom);
    }
    C2D_SetTintMode(C2D_TintMult);
}

static void (*g_underlay)(float eye, float slider);
void scene_set_font(C2D_Font font, C2D_TextBuf buf) { g_font = font; g_tbuf = buf; }
void scene_set_underlay(void (*fn)(float eye, float slider)) { g_underlay = fn; }
const C2D_Image *scene_tex(int32_t path) { return tex_get(path); }

void scene_draw_image_full(int img, float eye, float slider)
{
    Shown s = {.tag = -1, .img = img, .xpos = 0.5f, .xanchor = 0.5f, .ypos = 1.0f, .yanchor = 1.0f,
               .zoom = 1.0f, .alpha = 1.0f, .atl = -1};
    draw_item(&s, eye, slider, 1.0f, 0);
}

static void draw_state(const SceneState *st, float eye, float slider, float dy)
{
    if (g_underlay) g_underlay(eye, slider);
    for (int i = 0; i < st->n; i++) draw_item(&st->items[i], eye, slider, 1.0f, dy);
}

void scene_begin_transition(const SceneState *old_state, int trans)
{
    g_trans = trans;
    g_trans_start = osGetTime();
    g_snap_valid = false;
    if (trans < 0 || trans >= S->ntrans) {
        g_trans = -1;
        return;
    }
    const TransDef *td = &S->trans[trans];
    if (td->kind == TR_VPUNCH || td->kind == TR_HPUNCH) return;
    // snapshot the old picture for both eyes
    float slider = osGet3DSliderState();
    for (int e = 0; e < 2; e++) {
        C2D_TargetClear(g_snap_rt[e], C2D_Color32(0, 0, 0, 255));
        C2D_SceneBegin(g_snap_rt[e]);
        draw_state(old_state, e == 0 ? -1.0f : 1.0f, slider, 0);
    }
    g_snap_valid = true;
}

bool scene_transition_active(void)
{
    if (g_trans < 0) return false;
    const TransDef *td = &S->trans[g_trans];
    u64 dur = td->kind == TR_FADE ? (u64)(td->t1 + td->t2 + td->t3) : (u64)td->t1;
    if (osGetTime() - g_trans_start >= dur) g_trans = -1;
    return g_trans >= 0;
}

void scene_finish_transition(void) { g_trans = -1; }

static void draw_snapshot(int eye_idx, float alpha)
{
    if (!g_snap_valid) return;
    alpha = alpha < 0 ? 0 : alpha > 1 ? 1 : alpha;
    C2D_Image img = {&g_snap_tex[eye_idx], &g_snap_sub};
    C2D_ImageTint tint;
    C2D_PlainImageTint(&tint, C2D_Color32(255, 255, 255, (u8)(255 * alpha)), 1.0f);
    C2D_SetTintMode(C2D_TintMult);
    C2D_DrawImageAt(img, 0, 0, 0.6f, &tint, 1.0f, 1.0f);
}

void scene_draw_eye(C3D_RenderTarget *target, const SceneState *st, float eye, float slider)
{
    C2D_SceneBegin(target);
    int eye_idx = eye > 0 ? 1 : 0;
    if (!scene_transition_active()) {
        draw_state(st, eye, slider, 0);
        return;
    }
    const TransDef *td = &S->trans[g_trans];
    float t = (float)(osGetTime() - g_trans_start);
    switch (td->kind) {
    case TR_DISSOLVE:
        draw_state(st, eye, slider, 0);
        draw_snapshot(eye_idx, 1.0f - t / (float)(td->t1 > 0 ? td->t1 : 1));
        break;
    case TR_FADE: {
        u32 c = td->color;
        float a;
        if (t < td->t1) {
            draw_snapshot(eye_idx, 1.0f);
            a = td->t1 ? t / td->t1 : 1.0f;
        } else if (t < td->t1 + td->t2) {
            a = 1.0f;
        } else {
            draw_state(st, eye, slider, 0);
            a = td->t3 ? 1.0f - (t - td->t1 - td->t2) / td->t3 : 0.0f;
        }
        if (a < 0) a = 0;
        if (a > 1) a = 1;
        C2D_DrawRectSolid(0, 0, 0.7f, 400, 240,
                          C2D_Color32(c >> 24, (c >> 16) & 0xFF, (c >> 8) & 0xFF, (u8)(255 * a)));
        break;
    }
    case TR_VPUNCH:
    case TR_HPUNCH: {
        float k = td->t1 > 0 ? 1.0f - t / (float)td->t1 : 0.0f;
        if (k < 0) k = 0;
        float off = sinf(t * 0.08f) * 4.0f * k;
        if (td->kind == TR_VPUNCH) {
            draw_state(st, eye, slider, off);
        } else {
            for (int i = 0; i < st->n; i++) {
                Shown s2 = st->items[i];
                s2.xpos += off / 400.0f;
                draw_item(&s2, eye, slider, 1.0f, 0);
            }
        }
        break;
    }
    }
}

// Draw the region (gx1,gy1)-(gx2,gy2) of a .t3x image (coords in its original
// 1920x1080-space pixels) at screen (sx,sy); k = screen px per original px.
void scene_draw_tex(int32_t path, float gx1, float gy1, float gx2, float gy2,
                    float sx, float sy, float k, float alpha)
{
    const C2D_Image *img = tex_get(path);
    if (!img) return;
    const Tex3DS_SubTexture *st = img->subtex;
    float w = st->width, h = st->height;  // texture px (already scaled by SCALE)
    if (gx2 <= gx1) { gx1 = 0; gx2 = w / SCALE; }
    if (gy2 <= gy1) { gy1 = 0; gy2 = h / SCALE; }
    float cx1 = gx1 * SCALE, cx2 = gx2 * SCALE, cy1 = gy1 * SCALE, cy2 = gy2 * SCALE;
    if (cx2 > w) cx2 = w;
    if (cy2 > h) cy2 = h;
    Tex3DS_SubTexture sub = {
        (u16)(cx2 - cx1), (u16)(cy2 - cy1),
        st->left + (cx1 / w) * (st->right - st->left),
        st->top + (cy1 / h) * (st->bottom - st->top),
        st->left + (cx2 / w) * (st->right - st->left),
        st->top + (cy2 / h) * (st->bottom - st->top),
    };
    C2D_Image part = {img->tex, &sub};
    C2D_ImageTint tint;
    C2D_PlainImageTint(&tint, C2D_Color32(255, 255, 255, (u8)(255 * alpha)), 1.0f);
    C2D_SetTintMode(C2D_TintMult);  // the default (solid) mode would paint the image plain white
    float s = k / SCALE;
    C2D_DrawImageAt(part, sx, sy, 0.5f, &tint, s, s);
}

float scene_x0(void) { return X0; }
