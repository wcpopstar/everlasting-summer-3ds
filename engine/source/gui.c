#include "gui.h"

#include <stdio.h>
#include <string.h>

static const char *font_files[GF_N] = {"sdmc:/es3ds/font.bcfnt", "sdmc:/es3ds/font_head.bcfnt", "sdmc:/es3ds/font_menu.bcfnt"};
static const char *img_files[GI_N] = {
    "dlg_day", "dlg_sunset", "dlg_night", "dlg_prologue", "leaves", "icons", "paper", "menubar", "misc",
    "nb_prefs", "nb_save", "nb_load", "nb_history", "title_bottom", "hot_0", "hot_1", "hot_2", "hot_3", "hot_4", "cards", "gal_locked"};

static C2D_Font g_fonts[GF_N];
static float g_kw[GF_N];  // char width units -> px at scale 1
static C2D_TextBuf g_tbuf, g_mbuf;
static C2D_SpriteSheet g_sheets[GI_N];
static C2D_Image g_img[GI_N];
static float g_hot[5][2];

static u32 utf8_decode(const char *s, int *len)
{
    const unsigned char *u = (const unsigned char *)s;
    if (u[0] < 0x80) { *len = 1; return u[0]; }
    if ((u[0] >> 5) == 6 && u[1]) { *len = 2; return ((u[0] & 0x1F) << 6) | (u[1] & 0x3F); }
    if ((u[0] >> 4) == 14 && u[1] && u[2]) { *len = 3; return ((u[0] & 0x0F) << 12) | ((u[1] & 0x3F) << 6) | (u[2] & 0x3F); }
    if (u[1] && u[2] && u[3]) { *len = 4; return ((u[0] & 7) << 18) | ((u[1] & 0x3F) << 12) | ((u[2] & 0x3F) << 6) | (u[3] & 0x3F); }
    *len = 1;
    return '?';
}

static float char_units(C2D_Font f, u32 cp)
{
    if (cp < 0x20) return 0;  // control marks ({w} pauses) take no room
    charWidthInfo_s *wi = C2D_FontGetCharWidthInfo(f, C2D_FontGlyphIndexFromCodePoint(f, cp));
    return wi ? wi->charWidth : 0;
}

static float units(GuiFont f, const char *s, int n)  // width of the first n bytes in char units
{
    float w = 0;
    for (int i = 0; i < n && s[i];) {
        int l;
        u32 cp = utf8_decode(s + i, &l);
        w += char_units(g_fonts[f], cp);
        i += l;
    }
    return w;
}

void gui_init(C2D_TextBuf tbuf)
{
    g_tbuf = tbuf;
    g_mbuf = C2D_TextBufNew(128);
    for (int f = 0; f < GF_N; f++) {
        g_fonts[f] = C2D_FontLoad(font_files[f]);
        if (!g_fonts[f]) g_fonts[f] = f ? g_fonts[0] : NULL;  // fall back to the main font
        // calibrate: measured width of a sample vs. the sum of its char widths
        const char *sample = "Съешь же ещё этих мягких булок, 0123456789";
        C2D_Text t;
        C2D_TextBufClear(g_mbuf);
        C2D_TextFontParse(&t, g_fonts[f], g_mbuf, sample);
        float w, h;
        C2D_TextGetDimensions(&t, 1.0f, 1.0f, &w, &h);
        float u = units(f, sample, strlen(sample));
        g_kw[f] = u > 0 ? w / u : 1.0f;
    }
    for (int i = 0; i < GI_N; i++) {
        char path[64];
        snprintf(path, sizeof path, "sdmc:/es3ds/gui/%s.t3x", img_files[i]);
        g_sheets[i] = C2D_SpriteSheetLoad(path);
        if (g_sheets[i]) g_img[i] = C2D_SpriteSheetGetImage(g_sheets[i], 0);
    }
    FILE *f = fopen("sdmc:/es3ds/gui/hot.txt", "r");
    if (f) {
        for (int i = 0; i < 5; i++)
            if (fscanf(f, "%f %f", &g_hot[i][0], &g_hot[i][1]) != 2) break;
        fclose(f);
    }
}

void gui_exit(void)
{
    for (int i = 0; i < GI_N; i++)
        if (g_sheets[i]) C2D_SpriteSheetFree(g_sheets[i]);
    for (int f = 0; f < GF_N; f++)
        if (g_fonts[f] && (f == 0 || g_fonts[f] != g_fonts[0])) C2D_FontFree(g_fonts[f]);
    C2D_TextBufDelete(g_mbuf);
}

C2D_Font gui_font(GuiFont f) { return g_fonts[f]; }

void gui_text(GuiFont f, const char *s, float x, float y, float z, float scale, u32 color, u32 shadow, u32 flags)
{
    C2D_Text t;
    C2D_TextFontParse(&t, g_fonts[f], g_tbuf, s);
    C2D_TextOptimize(&t);
    if (shadow) C2D_DrawText(&t, C2D_WithColor | flags, x + 1, y + 1, z, scale, scale, shadow, 0.0f);
    C2D_DrawText(&t, C2D_WithColor | flags, x, y, z + 0.001f, scale, scale, color, 0.0f);
}

float gui_text_width(GuiFont f, const char *s, float scale)
{
    float best = 0;
    while (*s) {
        int n = strcspn(s, "\n");
        float w = units(f, s, n);
        if (w > best) best = w;
        s += n;
        if (*s) s++;
    }
    return best * g_kw[f] * scale;
}

float gui_line_h(GuiFont f, float scale)
{
    FINF_s *fi = C2D_FontGetInfo(g_fonts[f]);
    return (fi ? fi->lineFeed : 30) * scale;
}

int gui_wrap(GuiFont f, char *s, float scale, float width)
{
    float limit = width / (g_kw[f] * scale);
    int lines = 1, line_start = 0, last_space = -1;
    float w = 0;
    for (int i = 0; s[i];) {
        if (s[i] == '\n') {
            lines++;
            line_start = i + 1;
            last_space = -1;
            w = 0;
            i++;
            continue;
        }
        int l;
        u32 cp = utf8_decode(s + i, &l);
        if (cp == ' ') last_space = i;
        w += char_units(g_fonts[f], cp);
        if (w > limit && last_space > line_start) {
            s[last_space] = '\n';
            lines++;
            line_start = last_space + 1;
            last_space = -1;
            w = units(f, s + line_start, i + l - line_start);
        }
        i += l;
    }
    return lines;
}

bool gui_has(GuiImg i) { return g_sheets[i] != NULL; }

void gui_image(GuiImg i, float x, float y, float z, float scale, float alpha)
{
    if (!g_sheets[i]) return;
    C2D_ImageTint tint;
    C2D_PlainImageTint(&tint, C2D_Color32(255, 255, 255, (u8)(255 * alpha)), 1.0f);
    C2D_SetTintMode(C2D_TintMult);
    C2D_DrawImageAt(g_img[i], x, y, z, &tint, scale, scale);
}

void gui_image_part_ex(GuiImg i, float sx, float sy, float sw, float sh, float x, float y, float z, float scale,
                       float alpha, bool gray)
{
    if (!g_sheets[i]) return;
    const Tex3DS_SubTexture *st = g_img[i].subtex;
    const C3D_Tex *tex = g_img[i].tex;
    float u0 = st->left + sx / tex->width, u1 = st->left + (sx + sw) / tex->width;
    float v0 = st->top - sy / tex->height, v1 = st->top - (sy + sh) / tex->height;
    Tex3DS_SubTexture sub = {(u16)sw, (u16)sh, u0, v0, u1, v1};
    C2D_Image part = {g_img[i].tex, &sub};
    C2D_ImageTint tint;
    C2D_PlainImageTint(&tint, C2D_Color32(255, 255, 255, (u8)(255 * alpha)), 1.0f);
    C2D_SetTintMode(gray ? C2D_TintLuma : C2D_TintMult);
    C2D_DrawImageAt(part, x, y, z, &tint, scale, scale);
    C2D_SetTintMode(C2D_TintMult);
}

void gui_image_part(GuiImg i, float sx, float sy, float sw, float sh, float x, float y, float z, float scale,
                    float alpha)
{
    gui_image_part_ex(i, sx, sy, sw, sh, x, y, z, scale, alpha, false);
}

void gui_hot_pos(int i, float *x, float *y)
{
    *x = g_hot[i][0];
    *y = g_hot[i][1];
}

void gui_image_size(GuiImg i, float *w, float *h)
{
    *w = g_sheets[i] ? g_img[i].subtex->width : 0;
    *h = g_sheets[i] ? g_img[i].subtex->height : 0;
}
