// Interface art (romfs:/gui, made by tools/gui.py from the game's own GUI) + the game's fonts
#pragma once
#include <3ds.h>
#include <citro2d.h>
#include <stdbool.h>

typedef enum { GF_MAIN, GF_HEAD, GF_MENU, GF_N } GuiFont;  // calibri, corbel, century gothic

typedef enum {
    GI_DLG_DAY, GI_DLG_SUNSET, GI_DLG_NIGHT, GI_DLG_PROLOGUE,
    GI_LEAVES, GI_ICONS, GI_PAPER, GI_MENUBAR, GI_MISC,
    GI_NB_PREFS, GI_NB_SAVE, GI_NB_LOAD, GI_NB_HISTORY, GI_TITLE_BOTTOM,
    GI_HOT0, GI_HOT1, GI_HOT2, GI_HOT3, GI_HOT4, GI_CARDS, GI_GAL_LOCKED,
    GI_N
} GuiImg;

void gui_init(C2D_TextBuf tbuf);
void gui_exit(void);
C2D_Font gui_font(GuiFont f);

// text; shadow: 0 = none, else RGBA (C2D_Color32) of a 1px drop shadow
void gui_text(GuiFont f, const char *s, float x, float y, float z, float scale, u32 color, u32 shadow, u32 flags);
float gui_text_width(GuiFont f, const char *s, float scale);  // widest line
float gui_line_h(GuiFont f, float scale);
// greedy word wrap in place: spaces become '\n' (byte positions do not move); returns line count
int gui_wrap(GuiFont f, char *s, float scale, float width);

// whole image / a part of it (texture px), scaled
bool gui_has(GuiImg i);
void gui_image(GuiImg i, float x, float y, float z, float scale, float alpha);
void gui_image_part(GuiImg i, float sx, float sy, float sw, float sh, float x, float y, float z, float scale, float alpha);
void gui_hot_pos(int i, float *x, float *y);  // title board hotspot, top-screen px (before the board offset)
void gui_image_size(GuiImg i, float *w, float *h);
// like gui_image_part, grayscale when gray (inactive cards)
void gui_image_part_ex(GuiImg i, float sx, float sy, float sw, float sh, float x, float y, float z, float scale,
                       float alpha, bool gray);
