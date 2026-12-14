// script.bin loader — format written by tools/compile.py
#pragma once
#include <stdint.h>
#include <stdbool.h>

// keep in sync with tools/compile.py
enum {
    OP_NOP, OP_SAY, OP_SCENE, OP_SHOW, OP_SHOW_ATTR, OP_HIDE, OP_WITH, OP_PLAY, OP_STOP,
    OP_PAUSE, OP_WINDOW, OP_NVL_CLEAR, OP_MENU, OP_JUMP, OP_CALL, OP_RET, OP_JZ, OP_SET,
    OP_TIMEOFDAY, OP_SPRITETIME, OP_CHAPTER, OP_MODE, OP_UNSUPPORTED, OP_VOLUME,
    OP_NOTIFY, OP_END,
    OP_MAP_DISABLE_ALL, OP_MAP_ENABLE_ALL, OP_MAP_SET_ZONE, OP_MAP_RESET_ZONE, OP_MAP_ENABLE_EMPTY,
    OP_MAP_RESET_CURRENT, OP_MAP_DISABLE_CURRENT, OP_MAP_SET_CHIBI, OP_MAP_SHOW, OP_CARDS,
    OP_CREDITS, OP_CARDS_SETUP, OP_MOVIE,
};
enum {
    EX_END, EX_INT, EX_VAR, EX_NOT, EX_AND, EX_OR, EX_EQ, EX_NE, EX_LT, EX_LE, EX_GT,
    EX_GE, EX_ADD, EX_SUB, EX_MUL, EX_DIV, EX_MOD, EX_NEG,
};
enum { IMG_FILES, IMG_SOLID, IMG_ANIM, IMG_NONE, IMG_SNOW, IMG_ATL, IMG_TEXT };
enum { CHAR_NORMAL, CHAR_NARRATOR, CHAR_THOUGHT };
enum { TR_DISSOLVE, TR_FADE, TR_VPUNCH, TR_HPUNCH };

#define POS_KEEP (-0x7FFFFFFF)

typedef struct {
    int32_t path;  // string id of .t3x path
    int32_t x, y;  // offset in 1920x1080 space
} Layer;

typedef struct {
    int32_t name;  // string id
    int32_t kind;
    // IMG_FILES
    int32_t w, h, nlayers, gray;
    uint32_t tint[4];  // 0xRRGGBB per sprite time (day, sunset, night, prolog)
    const Layer *layers;
    // IMG_SOLID
    uint32_t color;  // 0xRRGGBBAA
    // IMG_ANIM
    int32_t nframes, repeat;
    const int32_t *frames;  // (image idx, ms) pairs
    // IMG_TEXT: color = text string id, w = size (px in 1080 space), tint[0] = RGBA, tint[1] = shadow RGBA
    // IMG_ATL: nframes entries of (child image idx, atl program, t0 ms, t1 ms or -1)
} ImageDef;

typedef struct {
    int32_t key, name, kind;
    uint32_t color[4];  // 0xRRGGBBAA per time of day
} CharDef;

typedef struct {
    int32_t name, kind, t1, t2, t3;  // ms
    uint32_t color;
} TransDef;

typedef struct {
    uint8_t *data;
    int nstr;
    const int32_t *stroff;
    const char *strblob;
    int nvars;
    const int32_t *vars;  // (name, init) pairs
    int nlabels;
    const int32_t *labels;  // (name, pc) pairs
    int nchars;
    const CharDef *chars;
    int ntrans;
    const TransDef *trans;
    int nimages;
    ImageDef *images;
    int nexprs;
    const int32_t **exprs;
    int ncode;
    const int32_t *code;
    // camp map
    int32_t map_pics[3];  // base, available, selected (.t3x path string ids)
    int nzones;
    const int32_t *zones;  // (key, name, x1, y1, x2, y2)
    int nchibi;
    const int32_t *chibi;  // (key, path)
    int32_t title_bg;
    int natl;
    const int32_t **atl;  // ATL programs: ntracks, (len, steps...)*
    int nsay;
    const int32_t *says;  // pcs of OP_SAY (ascending), text string id at pc + 2
    uint32_t hash;  // identifies this script build (for saves)
} Script;

bool script_load(Script *s, const char *path);
static inline const char *script_str(const Script *s, int id)
{
    return (id >= 0 && id < s->nstr) ? s->strblob + s->stroff[id] : "";
}
int script_label(const Script *s, const char *name);
int script_find_image(const Script *s, const char *name);
int script_find_str(const Script *s, const char *str);
int script_find_var(const Script *s, const char *name);
int script_label_at(const Script *s, int pc);  // index into labels of the label containing pc, -1 if none
uint32_t script_str_hash(const Script *s, int id);
int32_t script_eval(const Script *s, int expr, const int32_t *vars);
