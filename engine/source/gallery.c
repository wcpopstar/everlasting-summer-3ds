// Gallery: illustrations and backgrounds open up as the story shows them (like the original).
// List: sdmc:/es3ds/gallery.txt (tools/compile.py), thumbnails: gallery/thumbs.t3x (tools/gallery.py),
// what was seen: sdmc:/es3ds/gallery_seen.txt (one image name per line, "mu:<path>" for music).
// The music tab is the original's music room: tracks open up once heard in the story.
#include "gallery.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "audio.h"
#include "gui.h"
#include "scene.h"

#define ROOT "sdmc:/es3ds"
#define SEEN_PATH ROOT "/gallery_seen.txt"
#define MAX_ENT 512
#define TW 84
#define TH 47
#define COLS_ATLAS 12  // keep in sync with tools/gallery.py
#define GRID_C 3
#define GRID_R 3
#define PER_PAGE (GRID_C * GRID_R)
#define GX 26
#define GY 50
#define GDX (TW + 8)
#define GDY (TH + 8)

#define NTABS 3
#define TAB_MUSIC 2
#define MU_ROWS 8
#define MU_Y 50
#define MU_DY 19

typedef struct { int img, thumb; bool seen; char *name, *path; } Ent;

static const Script *S;
static Ent ents[NTABS][MAX_ENT];  // illustrations, backgrounds, music
static int nent[NTABS];
static bool dirty, open_now;
static int tab, sel[NTABS], playing = -1;
static C2D_SpriteSheet thumbs;
static C2D_Image thumbs_img;
static bool thumbs_dead;

static const char *tab_name[NTABS] = {"Иллюстрации", "Фоны", "Музыка"};
static int per_page(void) { return tab == TAB_MUSIC ? MU_ROWS : PER_PAGE; }

void gallery_init(const Script *s)
{
    S = s;
    FILE *f = fopen(ROOT "/gallery.txt", "r");
    if (!f) return;
    char line[256];
    int k = 0;
    while (fgets(line, sizeof line, f)) {
        char *tabc = strchr(line, '\t');
        if (!tabc || strlen(line) < 4) continue;
        *tabc = 0;
        if (!strncmp(line, "mu ", 3)) {  // music: "mu <title>\t<path>", no thumbnail
            char *path = tabc + 1;
            path[strcspn(path, "\r\n")] = 0;
            if (nent[TAB_MUSIC] < MAX_ENT)
                ents[TAB_MUSIC][nent[TAB_MUSIC]++] = (Ent){-1, -1, false, strdup(line + 3), strdup(path)};
            continue;
        }
        int kind = !strncmp(line, "bg ", 3) ? 1 : 0;
        int img = script_find_image(S, line + 3);
        if (img >= 0 && nent[kind] < MAX_ENT) ents[kind][nent[kind]++] = (Ent){img, k, false, NULL, NULL};
        k++;
    }
    fclose(f);
    f = fopen(SEEN_PATH, "r");
    if (!f) return;
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        if (!strncmp(line, "mu:", 3)) {
            for (int i = 0; i < nent[TAB_MUSIC]; i++)
                if (!strcmp(ents[TAB_MUSIC][i].path, line + 3)) ents[TAB_MUSIC][i].seen = true;
            continue;
        }
        int img = script_find_image(S, line);
        for (int t = 0; t < 2 && img >= 0; t++)
            for (int i = 0; i < nent[t]; i++)
                if (ents[t][i].img == img) ents[t][i].seen = true;
    }
    fclose(f);
}

void gallery_mark(int img)
{
    for (int t = 0; t < 2; t++)
        for (int i = 0; i < nent[t]; i++)
            if (ents[t][i].img == img && !ents[t][i].seen) {
                ents[t][i].seen = true;
                dirty = true;
            }
}

void gallery_mark_music(const char *path)
{
    for (int i = 0; i < nent[TAB_MUSIC]; i++)
        if (!ents[TAB_MUSIC][i].seen && !strcmp(ents[TAB_MUSIC][i].path, path)) {
            ents[TAB_MUSIC][i].seen = true;
            dirty = true;
        }
}

void gallery_save(void)
{
    if (!dirty) return;
    FILE *f = fopen(SEEN_PATH ".tmp", "w");
    if (!f) return;
    bool ok = true;
    for (int t = 0; t < 2; t++)
        for (int i = 0; i < nent[t]; i++)
            if (ents[t][i].seen && fprintf(f, "%s\n", script_str(S, S->images[ents[t][i].img].name)) < 0) ok = false;
    for (int i = 0; i < nent[TAB_MUSIC]; i++)
        if (ents[TAB_MUSIC][i].seen && fprintf(f, "mu:%s\n", ents[TAB_MUSIC][i].path) < 0) ok = false;
    if (fclose(f) == 0 && ok) {
        remove(SEEN_PATH);
        rename(SEEN_PATH ".tmp", SEEN_PATH);
        dirty = false;
    } else {
        remove(SEEN_PATH ".tmp");
    }
}

static int count_seen(int t)
{
    int n = 0;
    for (int i = 0; i < nent[t]; i++) n += ents[t][i].seen;
    return n;
}

void gallery_open(void)
{
    gallery_save();
    open_now = true;
    if (thumbs_dead) thumbs_dead = false;  // still loaded from the last visit
    if (!thumbs) {
        thumbs = C2D_SpriteSheetLoad(ROOT "/gallery/thumbs.t3x");
        if (thumbs) thumbs_img = C2D_SpriteSheetGetImage(thumbs, 0);
    }
}

void gallery_gc(void)  // after C3D_FrameBegin: the GPU is done with the last frame
{
    if (thumbs_dead && thumbs) {
        C2D_SpriteSheetFree(thumbs);
        thumbs = NULL;
    }
    thumbs_dead = false;
}

static void play(int i)
{
    if (i == playing) {  // the same track again: stop
        audio_stop("music", 800);
        playing = -1;
        return;
    }
    char full[256];
    snprintf(full, sizeof full, ROOT "/%s", ents[TAB_MUSIC][i].path);
    audio_play("music", full, 500, true);
    playing = i;
}

static void close_gallery(void)
{
    if (playing >= 0) audio_stop("music", 800);
    playing = -1;
    open_now = false;
    thumbs_dead = true;
}

static void move(int d)
{
    int n = nent[tab];
    if (n <= 0) return;
    sel[tab] = (sel[tab] + d + n) % n;
}

bool gallery_update(u32 kd, const touchPosition *tp)
{
    if (kd & (KEY_B | KEY_START)) {
        close_gallery();
        return false;
    }
    if (kd & KEY_X) tab = (tab + 1) % NTABS;
    int pp = per_page();
    if (tab == TAB_MUSIC) {
        if (kd & KEY_DDOWN) move(1);
        if (kd & KEY_DUP) move(-1);
        if (kd & (KEY_R | KEY_DRIGHT)) move(pp);
        if (kd & (KEY_L | KEY_DLEFT)) move(-pp);
        if ((kd & KEY_A) && nent[tab] && ents[tab][sel[tab]].seen) play(sel[tab]);
    } else {
        int col = (sel[tab] % PER_PAGE) % GRID_C;
        if (kd & KEY_DRIGHT) move(col == GRID_C - 1 ? PER_PAGE - GRID_C + 1 : 1);
        if (kd & KEY_DLEFT) move(col == 0 ? -(PER_PAGE - GRID_C + 1) : -1);
        if (kd & KEY_DDOWN) move(GRID_C);
        if (kd & KEY_DUP) move(-GRID_C);
        if (kd & KEY_R) move(PER_PAGE);
        if (kd & KEY_L) move(-PER_PAGE);
    }
    if (kd & KEY_TOUCH) {
        if (tp->py >= 26 && tp->py < 44) {  // tabs
            tab = tp->px < 115 ? 0 : tp->px < 205 ? 1 : 2;
        } else if (tp->py >= 206) {  // footer: page arrows
            move(tp->px < 160 ? -pp : pp);
        } else if (tab == TAB_MUSIC) {
            int r = (tp->py - MU_Y) / MU_DY;
            int i = sel[tab] / pp * pp + r;
            if (tp->py >= MU_Y && r < MU_ROWS && i < nent[tab]) {
                if (i == sel[tab] && ents[tab][i].seen) play(i);  // second tap plays
                sel[tab] = i;
            }
        } else {
            int c = (tp->px - GX) / GDX, r = (tp->py - GY) / GDY;
            if (tp->px >= GX && tp->py >= GY && c < GRID_C && r < GRID_R) {
                int i = sel[tab] / PER_PAGE * PER_PAGE + r * GRID_C + c;
                if (i < nent[tab]) sel[tab] = i;
            }
        }
    }
    return true;
}

bool gallery_is_open(void) { return open_now; }

void gallery_draw_top(float eye, float slider)
{
    C2D_DrawRectSolid(0, 0, 0.05f, 400, 240, C2D_Color32(0, 0, 0, 255));
    if (tab == TAB_MUSIC) {  // the camp at the title board, dimmed, with the track name in front of it
        scene_draw_tex(S->title_bg, 0, 0, 0, 0, scene_x0() + eye * slider * 4.0f, 0, 240.0f / 1080.0f, 1.0f);
        C2D_DrawRectSolid(0, 0, 0.6f, 400, 240, C2D_Color32(0, 0, 0, 150));
        float dx = -eye * slider * 2.5f;
        u32 gold = C2D_Color32(0xff, 0xdd, 0x7d, 255), black = C2D_Color32(0, 0, 0, 255);
        if (playing >= 0) {
            gui_text(GF_MAIN, "Сейчас играет", 200 + dx, 86, 0.9f, 0.5f, C2D_Color32(220, 220, 220, 255), black,
                     C2D_AlignCenter);
            gui_text(GF_HEAD, ents[TAB_MUSIC][playing].name, 200 + dx, 104, 0.9f, 0.8f, gold, black, C2D_AlignCenter);
        } else {
            gui_text(GF_HEAD, "Музыка", 200 + dx, 96, 0.9f, 0.8f, gold, black, C2D_AlignCenter);
            gui_text(GF_MAIN, "A — включить трек", 200 + dx, 128, 0.9f, 0.45f, C2D_Color32(220, 220, 220, 255),
                     black, C2D_AlignCenter);
        }
        return;
    }
    if (nent[tab] <= 0) return;
    const Ent *e = &ents[tab][sel[tab]];
    if (e->seen) {
        scene_draw_image_full(e->img, eye, slider);
    } else {
        gui_text(GF_HEAD, "Ещё не открыто", 200 - eye * slider * 2.0f, 104, 0.9f, 0.8f,
                 C2D_Color32(0xff, 0xdd, 0x7d, 255), C2D_Color32(0, 0, 0, 255), C2D_AlignCenter);
    }
}

void gallery_draw_bottom(void)
{
    u32 ink = C2D_Color32(0x4d, 0x2e, 0x19, 255), ink2 = C2D_Color32(0xa2, 0x71, 0x46, 255);
    gui_image(GI_NB_LOAD, 0, 0, 0.1f, 1.0f, 1.0f);
    gui_text(GF_HEAD, "Галерея", 160, 6, 0.7f, 0.7f, ink, 0, C2D_AlignCenter);
    for (int t = 0; t < NTABS; t++) {
        char s[48];
        snprintf(s, sizeof s, "%s %d/%d", tab_name[t], count_seen(t), nent[t]);
        float x = t == 0 ? 72 : t == 1 ? 160 : 248;
        gui_text(GF_MAIN, s, x, 28, 0.7f, 0.4f, t == tab ? ink : C2D_Color32(0x7a, 0x5a, 0x40, 255), 0, C2D_AlignCenter);
        if (t == tab) {
            float w = gui_text_width(GF_MAIN, s, 0.4f);
            C2D_DrawRectSolid(x - w / 2, 42, 0.7f, w, 2, ink2);
        }
    }
    int pp = per_page();
    int n = nent[tab], page = sel[tab] / pp, pages = (n + pp - 1) / pp;
    if (tab == TAB_MUSIC) {
        for (int k = 0; k < MU_ROWS; k++) {
            int i = page * MU_ROWS + k;
            if (i >= n) break;
            const Ent *e = &ents[tab][i];
            float y = MU_Y + k * MU_DY;
            if (i == sel[tab]) C2D_DrawRectSolid(30, y - 1, 0.4f, 260, MU_DY - 1, C2D_Color32(0xff, 0xc8, 0x50, 110));
            if (i == playing) gui_image_part(GI_MISC, 20, 20, 13, 17, 36, y, 0.6f, 1.0f, 1.0f);  // leaf
            char row[96];
            snprintf(row, sizeof row, "%d. %s", i + 1, e->seen ? e->name : "???");
            gui_text(GF_MAIN, row, 54, y + 1, 0.7f, 0.5f,
                     !e->seen ? C2D_Color32(0x7a, 0x5a, 0x40, 170) : i == sel[tab] ? ink2 : ink, 0, 0);
        }
    }
    for (int k = 0; k < PER_PAGE && tab != TAB_MUSIC; k++) {
        int i = page * PER_PAGE + k;
        if (i >= n) break;
        const Ent *e = &ents[tab][i];
        float x = GX + (k % GRID_C) * GDX, y = GY + (k / GRID_C) * GDY;
        if (i == sel[tab]) C2D_DrawRectSolid(x - 2, y - 2, 0.4f, TW + 4, TH + 4, C2D_Color32(0xff, 0xc8, 0x50, 255));
        else C2D_DrawRectSolid(x - 1, y - 1, 0.4f, TW + 2, TH + 2, C2D_Color32(0x6b, 0x4a, 0x2e, 255));
        if (e->seen && thumbs) {
            Tex3DS_SubTexture sub;
            const C3D_Tex *tex = thumbs_img.tex;
            float sx = (e->thumb % COLS_ATLAS) * TW, sy = (e->thumb / COLS_ATLAS) * TH;
            sub.width = TW;
            sub.height = TH;
            sub.left = thumbs_img.subtex->left + sx / tex->width;
            sub.right = thumbs_img.subtex->left + (sx + TW) / tex->width;
            sub.top = thumbs_img.subtex->top - sy / tex->height;
            sub.bottom = thumbs_img.subtex->top - (sy + TH) / tex->height;
            C2D_Image part = {thumbs_img.tex, &sub};
            C2D_DrawImageAt(part, x, y, 0.5f, NULL, 1.0f, 1.0f);
        } else if (gui_has(GI_GAL_LOCKED)) {
            gui_image(GI_GAL_LOCKED, x, y, 0.5f, 1.0f, 1.0f);
        } else {
            C2D_DrawRectSolid(x, y, 0.5f, TW, TH, C2D_Color32(60, 60, 60, 255));
        }
    }
    char foot[160];
    snprintf(foot, sizeof foot, tab == TAB_MUSIC ? "< стр. %d/%d >   A — играть/стоп, L/R — листать, X — вкладка, B — назад"
                                                 : "< стр. %d/%d >   L/R — листать, X — вкладка, B — назад",
             page + 1, pages ? pages : 1);
    gui_text(GF_MAIN, foot, 160, 210, 0.7f, 0.36f, C2D_Color32(0xf0, 0xe2, 0xc0, 255), C2D_Color32(0, 0, 0, 200),
             C2D_AlignCenter);
}
