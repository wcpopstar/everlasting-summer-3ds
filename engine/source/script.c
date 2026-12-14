#include "script.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    const int32_t *p, *end;
    bool ok;
} Rd;

static int32_t rd(Rd *r)
{
    if (r->p >= r->end) {
        r->ok = false;
        return 0;
    }
    return *r->p++;
}

static const int32_t *take(Rd *r, int n)
{
    if (n < 0 || r->p + n > r->end) {
        r->ok = false;
        return r->p;
    }
    const int32_t *q = r->p;
    r->p += n;
    return q;
}

bool script_load(Script *s, const char *path)
{
    memset(s, 0, sizeof(*s));
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (size < 16) {
        fclose(f);
        return false;
    }
    s->data = malloc(size);
    if (!s->data || fread(s->data, 1, size, f) != (size_t)size) {
        fclose(f);
        return false;
    }
    fclose(f);
    if (memcmp(s->data, "ESB1", 4) != 0) return false;

    Rd r = {(const int32_t *)(s->data + 4), (const int32_t *)(s->data + size), true};
    s->nstr = rd(&r);
    int bloblen = rd(&r);
    s->stroff = take(&r, s->nstr);
    s->strblob = (const char *)r.p;
    take(&r, (bloblen + 3) / 4);

    s->nvars = rd(&r);
    s->vars = take(&r, s->nvars * 2);
    s->nlabels = rd(&r);
    s->labels = take(&r, s->nlabels * 2);
    s->nchars = rd(&r);
    s->chars = (const CharDef *)take(&r, s->nchars * 7);
    s->ntrans = rd(&r);
    s->trans = (const TransDef *)take(&r, s->ntrans * 6);

    s->nimages = rd(&r);
    s->images = calloc(s->nimages, sizeof(ImageDef));
    for (int i = 0; i < s->nimages && r.ok; i++) {
        ImageDef *im = &s->images[i];
        im->name = rd(&r);
        im->kind = rd(&r);
        switch (im->kind) {
        case IMG_FILES:
            im->w = rd(&r);
            im->h = rd(&r);
            im->nlayers = rd(&r);
            im->gray = rd(&r);
            for (int t = 0; t < 4; t++) im->tint[t] = rd(&r);
            im->layers = (const Layer *)take(&r, im->nlayers * 3);
            break;
        case IMG_SOLID:
        case IMG_SNOW:
            im->color = rd(&r);
            break;
        case IMG_TEXT:
            im->color = rd(&r);
            im->w = rd(&r);
            im->tint[0] = rd(&r);
            im->tint[1] = rd(&r);
            break;
        case IMG_ATL:
            im->nframes = rd(&r);
            im->frames = take(&r, im->nframes * 4);
            break;
        case IMG_ANIM:
            im->nframes = rd(&r);
            im->repeat = rd(&r);
            im->frames = take(&r, im->nframes * 2);
            break;
        default:
            break;
        }
    }

    s->nexprs = rd(&r);
    s->exprs = calloc(s->nexprs ? s->nexprs : 1, sizeof(int32_t *));
    for (int i = 0; i < s->nexprs && r.ok; i++) {
        int n = rd(&r);
        s->exprs[i] = take(&r, n);
    }
    s->ncode = rd(&r);
    s->code = take(&r, s->ncode);
    for (int i = 0; i < 3; i++) s->map_pics[i] = rd(&r);
    s->nzones = rd(&r);
    s->zones = take(&r, s->nzones * 6);
    s->nchibi = rd(&r);
    s->chibi = take(&r, s->nchibi * 2);
    s->title_bg = rd(&r);
    s->natl = rd(&r);
    s->atl = calloc(s->natl ? s->natl : 1, sizeof(int32_t *));
    for (int i = 0; i < s->natl && r.ok; i++) {
        int n = rd(&r);
        s->atl[i] = take(&r, n);
    }
    s->nsay = rd(&r);
    s->says = take(&r, s->nsay);
    // FNV-1a over the code section
    uint32_t h = 2166136261u;
    for (int i = 0; i < s->ncode; i++) h = (h ^ (uint32_t)s->code[i]) * 16777619u;
    s->hash = h ^ (uint32_t)s->nstr;
    return r.ok;
}

int script_label(const Script *s, const char *name)
{
    for (int i = 0; i < s->nlabels; i++)
        if (!strcmp(script_str(s, s->labels[i * 2]), name)) return s->labels[i * 2 + 1];
    return -1;
}

int script_find_image(const Script *s, const char *name)
{
    for (int i = 0; i < s->nimages; i++)
        if (!strcmp(script_str(s, s->images[i].name), name)) return i;
    return -1;
}

int script_find_str(const Script *s, const char *str)
{
    for (int i = 0; i < s->nstr; i++)
        if (!strcmp(s->strblob + s->stroff[i], str)) return i;
    return -1;
}

int script_find_var(const Script *s, const char *name)
{
    for (int i = 0; i < s->nvars; i++)
        if (!strcmp(script_str(s, s->vars[i * 2]), name)) return i;
    return -1;
}

int script_label_at(const Script *s, int pc)
{
    int best = -1;
    for (int i = 0; i < s->nlabels; i++) {
        int lp = s->labels[i * 2 + 1];
        if (lp <= pc && (best < 0 || lp > s->labels[best * 2 + 1])) best = i;
    }
    return best;
}

uint32_t script_str_hash(const Script *s, int id)
{
    uint32_t h = 2166136261u;
    for (const char *p = script_str(s, id); *p; p++) h = (h ^ (uint8_t)*p) * 16777619u;
    return h;
}

int32_t script_eval(const Script *s, int expr, const int32_t *vars)
{
    if (expr < 0 || expr >= s->nexprs) return 1;
    const int32_t *p = s->exprs[expr];
    int32_t st[32];
    int sp = 0;
#define POP() (sp > 0 ? st[--sp] : 0)
#define PUSH(v) do { if (sp < 32) st[sp++] = (v); } while (0)
    for (;;) {
        int32_t op = *p++;
        int32_t a, b;
        switch (op) {
        case EX_END: return sp ? st[sp - 1] : 0;
        case EX_INT: PUSH(*p++); break;
        case EX_VAR: a = *p++; PUSH((a >= 0 && a < s->nvars) ? vars[a] : 0); break;
        case EX_NOT: a = POP(); PUSH(!a); break;
        case EX_NEG: a = POP(); PUSH(-a); break;
        default:
            b = POP();
            a = POP();
            switch (op) {
            case EX_AND: PUSH(a && b); break;
            case EX_OR: PUSH(a || b); break;
            case EX_EQ: PUSH(a == b); break;
            case EX_NE: PUSH(a != b); break;
            case EX_LT: PUSH(a < b); break;
            case EX_LE: PUSH(a <= b); break;
            case EX_GT: PUSH(a > b); break;
            case EX_GE: PUSH(a >= b); break;
            case EX_ADD: PUSH(a + b); break;
            case EX_SUB: PUSH(a - b); break;
            case EX_MUL: PUSH(a * b); break;
            case EX_DIV: {  // Python 2 int division floors
                int32_t q = b ? a / b : 0;
                if (b && (a % b) && ((a < 0) != (b < 0))) q--;
                PUSH(q);
                break;
            }
            case EX_MOD: {  // Python modulo takes the sign of the divisor
                int32_t m = b ? a % b : 0;
                if (m && ((m < 0) != (b < 0))) m += b;
                PUSH(m);
                break;
            }
            default: return 0;
            }
        }
    }
#undef POP
#undef PUSH
}
