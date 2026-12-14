// Day 2 card minigame — native port of the original card_game_engine.rpy / rivals.rpy.
// The state machine mirrors the original cards_gameloop one state per pass; "sub"
// lets a state resume after a scenario interruption label (call) has returned.
#include "cards.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "audio.h"
#include "gui.h"
#include "scene.h"

#define N 7
#define N_XCHANGES 2
#define N_CYCLES 3
#define MAXD 16
#define DATA_ROOT "sdmc:/es3ds"

enum { RIVAL_UN, RIVAL_US, RIVAL_DV };
// answers
#define ANS_MY(i) (i)
#define ANS_RIVAL(i) (10 + (i))
#define ANS_END 100
#define ANS_OK 200
// clickable masks
#define CL_MY 1
#define CL_RIVAL_ALLOWED 2
#define CL_MY_CARD 4
#define CL_END 8
#define CL_OK 16

typedef struct {
    int v, suit;          // v = 0: the "none" placeholder card
    bool vis;             // 'VISIBLE' / 'INVISIBLE'
    bool interesting, hot, allow;
    int dy;               // lift in 1920x1080 space (-40 = selected)
    float x, y;           // animated position (1920x1080 space)
} Card;

static const Script *S;
static int32_t *g_vars;
static int var_visible = -1, var_invisible = -1;
static C2D_Font g_font;
static C2D_TextBuf g_tbuf;

static Card my[N], rv[N];
static int state, sub, cycles_left, changes_left, my_card, rival_card, prev_answer, result;
static bool active, in_call, waiting;
static u64 wait_until;
static int ask_mask, got, cursor = -1;

static int rival_kind, rival_name = -1, ava_body = -1, ava_emo = -1;
static int nd;
static int32_t dtab[MAXD][4];
static bool consumed[MAXD];

// texture string ids
static int32_t tex_card[14][4], tex_cover = -1, tex_none = -1, tex_up = -1, tex_down = -1;
static int img_bg = -1;
static u64 last_anim;

extern void cards_log(const char *fmt, ...);
static const char *SUITS[4] = {"2ch", "ussr", "utan", "uvao"};


void cards_init(const Script *s, int32_t *vars, C2D_Font font, C2D_TextBuf tbuf)
{
    S = s;
    g_vars = vars;
    g_font = font;
    g_tbuf = tbuf;
    var_visible = script_find_var(S, "VISIBLE");
    var_invisible = script_find_var(S, "INVISIBLE");
    char p[64];
    for (int v = 1; v <= 13; v++)
        for (int t = 0; t < 4; t++) {
            snprintf(p, sizeof p, "images/cards/%d_%s.t3x", v, SUITS[t]);
            tex_card[v][t] = script_find_str(S, p);
        }
    tex_cover = script_find_str(S, "images/cards/cover.t3x");
    tex_none = script_find_str(S, "images/misc/none.t3x");
    tex_up = script_find_str(S, "images/misc/up.t3x");
    tex_down = script_find_str(S, "images/misc/down.t3x");
    img_bg = script_find_image(S, "bg hall");
}

void cards_reset(void)
{
    active = in_call = waiting = false;
    nd = 0;
}

bool cards_active(void) { return active; }
int cards_state(void) { return state; }

static void sfx(const char *name)
{
    char path[128];
    snprintf(path, sizeof path, DATA_ROOT "/sound/sfx/cardgame/new/%s.ogg", name);
    audio_play("sound", path, 0, false);
}

void cards_setup(const int32_t *a)
{
    rival_kind = a[0];
    rival_name = a[1];
    ava_body = a[2];
    ava_emo = a[3];
    nd = a[4] < MAXD ? a[4] : MAXD;
    for (int i = 0; i < nd; i++) {
        memcpy(dtab[i], a + 5 + i * 4, sizeof dtab[i]);
        consumed[i] = false;
    }

    // generate_cards(): 2*N distinct random cards
    int set[2 * N][2];
    for (int k = 0; k < 2 * N;) {
        int v = 1 + rand() % 13, t = rand() % 4;
        bool dup = false;
        for (int j = 0; j < k; j++) dup |= set[j][0] == v && set[j][1] == t;
        if (dup) continue;
        set[k][0] = v;
        set[k][1] = t;
        k++;
    }
    for (int i = 0; i < N; i++) {
        rv[i] = (Card){set[i][0], set[i][1], false, false, false, false, 0, 855, 382};
        my[i] = (Card){set[N + i][0], set[N + i][1], true, false, false, false, 0, 855, 382};
    }
    rv[0].v = my[0].v = 0;  // CARD_GAME_WITH_EXCHANGE = False
    cycles_left = N_CYCLES;
    changes_left = N_XCHANGES;
    state = CS_INIT;
    sub = 0;
    result = CS_DRAW;
    active = false;
}

void cards_enter(void)
{
    cards_log("cards_enter active=%d\n", active);
    if (!active) {  // jump cards_gameloop right after generate_cards()
        active = true;
        waiting = false;
        ask_mask = 0;
        char d[16];
        snprintf(d, sizeof d, "deal_card_%d", 1 + rand() % 4);
        sfx(d);
    }
    in_call = false;
    last_anim = osGetTime();
}

// ------------------------------------------------------------------ rules
static int card_value(const Card *c) { return c->v == 1 ? 14 : c->v; }

static void clear_interest(void)
{
    for (int i = 0; i < N; i++) my[i].interesting = rv[i].interesting = false;
}

static void move_buttons(Card *a, int k, Card *b, int j)
{
    for (int i = 0; i < N; i++) my[i].hot = rv[i].hot = false;
    a[k].hot = b[j].hot = true;
    Card t = a[k];
    a[k] = b[j];
    b[j] = t;
}

static int none_index(const Card *set)
{
    int x = 0;
    for (int i = 0; i < N; i++)
        if (set[i].v == 0) x = i;
    return x;
}

static void xchange_cards(void)
{
    clear_interest();
    my[my_card].vis = false;
    rv[rival_card].vis = true;
    move_buttons(my, my_card, rv, rival_card);
    char t[16];
    snprintf(t, sizeof t, "take_card_%d", 1 + rand() % 3);
    sfx(t);
}

static void sort_cards(Card *set)  // stable, by card_value
{
    for (int i = 1; i < N; i++) {
        Card c = set[i];
        int j = i - 1;
        while (j >= 0 && card_value(&set[j]) > card_value(&c)) { set[j + 1] = set[j]; j--; }
        set[j + 1] = c;
    }
}

typedef struct { int len, val; } Group;

static int what_category(Card *set, Group *g, int *ng)
{
    int summ = 0;
    *ng = 0;
    for (int i = 0; i < N; i++) set[i].interesting = false;
    for (int len = 4; len >= 2; len--)
        for (int i = 0; i <= N - len; i++) {
            if (set[i].interesting) continue;
            bool ok = true;
            for (int j = i + 1; j < i + len; j++)
                if (card_value(&set[j]) != card_value(&set[i])) ok = false;
            if (!ok) continue;
            for (int j = i; j < i + len; j++) set[j].interesting = true;
            g[(*ng)++] = (Group){len, card_value(&set[i])};
            summ += len;
        }
    if (summ == 0) {
        set[N - 1].interesting = true;
        g[0] = (Group){1, card_value(&set[N - 1])};
        *ng = 1;
        return 1;
    }
    return summ;
}

static void sort_groups(Group *g, int n)  // cmpset: by len desc, then value desc
{
    for (int i = 1; i < n; i++) {
        Group x = g[i];
        int j = i - 1;
        while (j >= 0 && (g[j].len < x.len || (g[j].len == x.len && g[j].val < x.val))) { g[j + 1] = g[j]; j--; }
        g[j + 1] = x;
    }
}

static int count_score(void)
{
    Group gm[N], gr[N];
    int nm, nr;
    int rm = what_category(my, gm, &nm), rr = what_category(rv, gr, &nr);
    sort_groups(gm, nm);
    sort_groups(gr, nr);
    if (rm > rr) return CS_WIN;
    if (rm < rr) return CS_FAIL;
    if (nm < nr) return CS_WIN;
    if (nm > nr) return CS_FAIL;
    for (int i = 0; i < nm; i++) {
        if (gm[i].len != gr[i].len) return gm[i].len > gr[i].len ? CS_WIN : CS_FAIL;
        if (gm[i].val != gr[i].val) return gm[i].val > gr[i].val ? CS_WIN : CS_FAIL;
    }
    return CS_DRAW;
}

// ------------------------------------------------------------------ rivals (rivals.rpy)
static int pick_random_real(void)
{
    int x, tries = 0;
    do x = rand() % N; while (my[x].v == 0 && ++tries < 1000);
    return x;
}

static int rival_pick_my_card(void)
{
    if (rival_kind == RIVAL_DV) {
        int set[N], n = 0;
        for (int i = 0; i < N; i++)
            if (my[i].hot && my[i].v != 0) set[n++] = i;
        return n ? set[rand() % n] : pick_random_real();
    }
    int x, tries = 0;  // Un (bounded: all real cards may be marked interesting)
    do x = rand() % N; while ((my[x].v == 0 || my[x].interesting) && ++tries < 1000);
    return tries < 1000 ? x : pick_random_real();
}

static int rival_pick_my_card_last(void)
{
    if (rival_kind != RIVAL_US) return rival_pick_my_card();
    int x = 0;
    for (int i = 0; i < N; i++)
        if (my[i].interesting) x = i;
    return x;
}

static void rival_allow_to_take(void)
{
    for (int i = 0; i < N; i++) rv[i].allow = rival_kind != RIVAL_US;
    if (rival_kind == RIVAL_US) {
        int i, tries = 0;
        do i = rand() % N; while (rv[i].hot && ++tries < 1000);
        rv[i].allow = rv[i].interesting = true;
    }
}

static void rival_what_to_xchange(int *pi, int *pj)
{
    int i, j;
    if (rival_kind == RIVAL_DV) {
        int tries = 0;
        do i = rand() % N; while (!rv[i].interesting && ++tries < 1000);
    } else {
        i = rand() % N;
    }
    do j = rand() % N; while (j == i);
    *pi = i;
    *pj = j;
}

// ------------------------------------------------------------------ state machine
static int interrupt(int32_t *label)
{
    for (int i = 0; i < nd; i++)
        if (!consumed[i] && dtab[i][2] == 0 && dtab[i][0] == cycles_left && dtab[i][1] == state) {
            consumed[i] = true;
            in_call = true;
            *label = dtab[i][3];
            return CARDS_CALL;
        }
    for (int i = 0; i < nd; i++)
        if (dtab[i][2] == 1 && dtab[i][0] == cycles_left && dtab[i][1] == state) {
            active = false;
            *label = dtab[i][3];
            return CARDS_JUMP;
        }
    return CARDS_CONTINUE;
}

static int wait_ms(int ms)
{
    waiting = true;
    wait_until = osGetTime() + ms;
    return CARDS_CONTINUE;
}

static int ask(int mask)
{
    ask_mask = mask;
    cursor = -1;
    return CARDS_CONTINUE;
}

static int next(int s)
{
    cards_log("cards state %d -> %d (cycles %d changes %d)\n", state, s, cycles_left, changes_left);
    state = s;
    sub = 0;
    if (s == CS_ME_SELECT_1) sfx("choose_card_2");
    if (s == CS_RIVAL_DEFEND) sfx("choose_card_1");
    return CARDS_CONTINUE;
}

#define INTERRUPT_AT(n)                               \
    if (sub == (n)) {                                 \
        int r_ = interrupt(label);                    \
        if (r_) return r_;                            \
        sub = (n) + 1;                                \
    }

static int step(int32_t *label)
{
    switch (state) {
    case CS_INIT:
        if (sub == 0) { sub = 1; return wait_ms(1000); }
        return next(CS_RIVAL_SELECT);

    case CS_RIVAL_SELECT:
        INTERRUPT_AT(0);
        if (sub == 1) {
            if (rival_kind == RIVAL_US) { sub = 2; return ask(CL_MY); }  // Ulyana: you pick for her
            my_card = rival_pick_my_card();
            sub = 3;
        }
        if (sub == 2) { my_card = got; sub = 3; }
        if (sub == 3) {
            clear_interest();
            my[my_card].interesting = true;
            sub = 4;
            return wait_ms(1000);
        }
        return next(rival_kind == RIVAL_US ? CS_RIVAL_GET : CS_ME_DEFEND_1);

    case CS_ME_DEFEND_1:
        INTERRUPT_AT(0);
        if (sub == 1) { sub = 2; return ask(CL_MY | CL_END); }
        sfx("choose_card_2");
        if (got == ANS_END) return next(CS_RIVAL_GET);
        my[got].dy = -40;
        prev_answer = got;
        return next(CS_ME_DEFEND_2);

    case CS_ME_DEFEND_2:
        INTERRUPT_AT(0);
        if (sub == 1) { sub = 2; return ask(CL_MY | CL_END); }
        sfx("choose_card_1");
        my[prev_answer].dy = 0;
        if (got == ANS_END) return next(CS_RIVAL_GET);
        if (got == prev_answer) return next(CS_ME_DEFEND_1);
        move_buttons(my, prev_answer, my, got);
        changes_left--;
        return next(changes_left == 0 ? CS_RIVAL_GET : CS_RIVAL_SELECT);

    case CS_RIVAL_GET:
        if (sub == 0) {
            if (changes_left == 0) my_card = rival_pick_my_card_last();
            clear_interest();
            my[my_card].interesting = true;
            sub = 1;
            return wait_ms(1000);
        }
        INTERRUPT_AT(1);
        rival_card = none_index(rv);
        xchange_cards();
        changes_left = N_XCHANGES;
        rival_allow_to_take();
        return next(CS_ME_SELECT_1);

    case CS_ME_SELECT_1:
        INTERRUPT_AT(0);
        my_card = none_index(my);
        return next(CS_ME_SELECT_2);

    case CS_ME_SELECT_2:
        INTERRUPT_AT(0);
        if (sub == 1) { sub = 2; return ask(CL_RIVAL_ALLOWED); }
        rival_card = got - 10;
        clear_interest();
        rv[rival_card].interesting = true;
        return next(CS_RIVAL_DEFEND);

    case CS_RIVAL_DEFEND:
        if (sub == 0) { sub = 1; return wait_ms(1000); }
        INTERRUPT_AT(1);
        if (changes_left == 0 || rival_kind == RIVAL_US) return next(CS_ME_GET);
        {
            changes_left--;
            int i, j;
            rival_what_to_xchange(&i, &j);
            move_buttons(rv, i, rv, j);
            bool t = rv[i].interesting;  // the arrow stays on the slot you picked
            rv[i].interesting = rv[j].interesting;
            rv[j].interesting = t;
        }
        return next(CS_ME_SELECT_2);

    case CS_ME_GET:
        INTERRUPT_AT(0);
        my[my_card].dy = 0;
        xchange_cards();
        cycles_left--;
        if (cycles_left != 0) {
            changes_left = N_XCHANGES;
            return next(CS_RIVAL_SELECT);
        }
        return next(CS_RESULTS);

    case CS_RESULTS:
        INTERRUPT_AT(0);
        if (sub == 1) { sub = 2; return wait_ms(2000); }
        if (sub == 2) {
            sort_cards(rv);
            sort_cards(my);
            for (int i = 0; i < N; i++) rv[i].vis = my[i].vis = true;
            result = count_score();
            sub = 3;
            return ask(CL_OK);
        }
        return next(result);

    default:  // win / draw / fail: the scenario must jump out here
        INTERRUPT_AT(0);
        active = false;
        *label = -1;
        return CARDS_JUMP;
    }
}

// ------------------------------------------------------------------ input
typedef struct { int ans; float x, y, w, h; } Hit;

#define BK 0.2f          // bottom screen: px per original px
#define B_DX 45.0f
#define B_OX 4.0f
#define B_RIVAL_Y 6.0f
#define B_MY_Y 171.0f

static bool clickable(int ans)
{
    if (ans == ANS_END) return ask_mask & CL_END;
    if (ans == ANS_OK) return ask_mask & CL_OK;
    // the "none" placeholder is a 1x1 px button in the original: never pickable
    if (ans >= 10) return (ask_mask & CL_RIVAL_ALLOWED) && rv[ans - 10].allow && rv[ans - 10].v != 0;
    if (my[ans].v == 0) return false;
    return (ask_mask & CL_MY) || ((ask_mask & CL_MY_CARD) && ans == my_card);
}

static int hits(Hit *h)
{
    int n = 0;
    for (int i = 0; i < N; i++)
        if (clickable(ANS_RIVAL(i)))
            h[n++] = (Hit){ANS_RIVAL(i), B_OX + i * B_DX, B_RIVAL_Y + rv[i].dy * BK, 210 * BK, 315 * BK};
    for (int i = 0; i < N; i++)
        if (clickable(ANS_MY(i)))
            h[n++] = (Hit){ANS_MY(i), B_OX + i * B_DX, B_MY_Y + my[i].dy * BK, 210 * BK, 315 * BK};
    if (clickable(ANS_END)) h[n++] = (Hit){ANS_END, 60, 146, 110, 22};
    if (clickable(ANS_OK)) h[n++] = (Hit){ANS_OK, 110, 132, 100, 30};
    return n;
}

static int poll_input(u32 kd, const touchPosition *tp)
{
    Hit h[2 * N + 2];
    int n = hits(h);
    if (!n) return -1;
    if (kd & KEY_TOUCH) {
        for (int i = 0; i < n; i++)
            if (tp->px >= h[i].x && tp->px < h[i].x + h[i].w && tp->py >= h[i].y && tp->py < h[i].y + h[i].h)
                return h[i].ans;
        return -1;
    }
    if (cursor < 0 || cursor >= n) cursor = 0;
    if (kd & (KEY_DRIGHT | KEY_CPAD_RIGHT)) cursor = (cursor + 1) % n;
    if (kd & (KEY_DLEFT | KEY_CPAD_LEFT)) cursor = (cursor + n - 1) % n;
    if (kd & (KEY_DUP | KEY_DDOWN | KEY_CPAD_UP | KEY_CPAD_DOWN)) {
        // jump to the other row, keeping the column
        bool rival_row = h[cursor].ans >= 10 && h[cursor].ans < ANS_END;
        float cx = h[cursor].x;
        int best = -1;
        for (int i = 0; i < n; i++) {
            bool r = h[i].ans >= 10 && h[i].ans < ANS_END;
            if (r == rival_row) continue;
            if (best < 0 || fabsf(h[i].x - cx) < fabsf(h[best].x - cx)) best = i;
        }
        if (best >= 0) cursor = best;
    }
    if ((kd & (KEY_X | KEY_Y)) && clickable(ANS_END)) return ANS_END;
    if (kd & KEY_A) return h[cursor].ans;
    return -1;
}

int cards_update(u32 kd, const touchPosition *tp, int32_t *label)
{
    for (int guard = 0; guard < 64; guard++) {
        if (waiting) {
            if (osGetTime() < wait_until) return CARDS_CONTINUE;
            waiting = false;
        }
        if (ask_mask) {
            int a = poll_input(kd, tp);
            if (a < 0) return CARDS_CONTINUE;
            got = a;
            ask_mask = 0;
            kd = 0;
        }
        int r = step(label);
        if (r != CARDS_CONTINUE) return r;
        if (waiting || ask_mask) continue;
    }
    return CARDS_CONTINUE;
}

// ------------------------------------------------------------------ drawing
static bool face_up(const Card *c)
{
    if (c->v == 0) return true;
    bool v = var_visible >= 0 ? g_vars[var_visible] != 0 : true;
    bool iv = var_invisible >= 0 ? g_vars[var_invisible] != 0 : false;
    return (c->vis && v) || (!c->vis && iv);
}

static int32_t card_tex(const Card *c)
{
    if (c->v == 0) return tex_none;
    if (!face_up(c)) return tex_cover;
    return tex_card[c->v][c->suit];
}

// a card from the 3DS card atlas (sdmc:/es3ds/gui/cards.t3x: 48x72 cells, enlarged corner index);
// falls back to the game's own card texture
#define CW 48.0f
#define CH 72.0f
static bool draw_img(int32_t path, float x, float y, float w, bool gray, u32 color);
static void draw_card(const Card *c, float x, float y, float w, bool gray)
{
    if (c->v == 0) return;
    int k = face_up(c) ? (c->v - 1) * 4 + c->suit : 52;
    if (gui_has(GI_CARDS))
        gui_image_part_ex(GI_CARDS, (k % 10) * CW, (k / 10) * CH, CW, CH, x, y, 0.5f, w / CW, 1.0f, gray);
    else
        draw_img(card_tex(c), x, y, w, gray, C2D_Color32(255, 255, 255, 255));
}

// draw a texture scaled to width w (screen px)
static bool draw_img(int32_t path, float x, float y, float w, bool gray, u32 color)
{
    if (path < 0 || path == tex_none) return false;
    const C2D_Image *img = scene_tex(path);
    if (!img || img->subtex->width == 0) return false;
    float s = w / img->subtex->width;
    C2D_ImageTint tint;
    C2D_PlainImageTint(&tint, color, 1.0f);
    C2D_SetTintMode(gray ? C2D_TintLuma : C2D_TintMult);
    C2D_DrawImageAt(*img, x, y, 0.5f, &tint, s, s);
    C2D_SetTintMode(C2D_TintMult);
    return true;
}

static void animate(void)
{
    u64 now = osGetTime();
    float dt = (now - last_anim) / 1000.0f;
    if (dt <= 0) return;
    last_anim = now;
    float k = dt * 9.0f;
    if (k > 1) k = 1;
    for (int i = 0; i < N; i++) {
        float tx = 225.0f * i + 50, tyr = 50.0f + rv[i].dy, tym = 715.0f + my[i].dy;
        rv[i].x += (tx - rv[i].x) * k;
        rv[i].y += (tyr - rv[i].y) * k;
        my[i].x += (tx - my[i].x) * k;
        my[i].y += (tym - my[i].y) * k;
    }
}

static bool show_input_state(void) { return !in_call; }

#define T_K (240.0f / 1080.0f)
#define T_OX 10.4f
#define T_SHIFT 7.0f

void cards_draw_underlay(float eye, float slider)
{
    if (!active && !in_call) return;
    animate();
    if (img_bg >= 0) scene_draw_image_full(img_bg, eye, slider);
    for (int row = 0; row < 2; row++) {
        Card *set = row ? my : rv;
        for (int i = 0; i < N; i++) {
            const Card *c = &set[i];
            float depth = row ? (c->dy < 0 ? -0.1f : 0.15f) : 0.5f;
            float x = T_OX + c->x * T_K + eye * depth * slider * T_SHIFT;
            float y = c->y * T_K;
            bool gray = !(show_input_state() && clickable(row ? ANS_MY(i) : ANS_RIVAL(i)));
            if (c->v == 0)
                C2D_DrawRectSolid(roundf(x), roundf(y), 0.5f, 210 * T_K, 315 * T_K, C2D_Color32(0, 0, 0, 60));
            draw_card(c, roundf(x), roundf(y), 210 * T_K, gray);
            if (c->interesting) {
                float ax = T_OX + (225.0f * i + 50 + 105 - 25) * T_K + eye * depth * slider * T_SHIFT;
                float ay = row ? (715 - 100) * T_K : (50 + 315 + 20) * T_K;
                draw_img(row ? tex_down : tex_up, roundf(ax), roundf(ay), 50 * T_K, false, C2D_Color32(255, 255, 255, 255));
            }
        }
    }
}

static void text(const char *s, float x, float y, float sc, u32 col, bool center)
{
    C2D_Text t;
    C2D_TextFontParse(&t, g_font, g_tbuf, s);
    C2D_TextOptimize(&t);
    C2D_DrawText(&t, C2D_WithColor | (center ? C2D_AlignCenter : 0), x, y, 0.6f, sc, sc, col);
}

static const char *phase_name(void)
{
    switch (state) {
    case CS_ME_DEFEND_1: case CS_ME_DEFEND_2: case CS_RIVAL_DEFEND: return "Защита";
    case CS_ME_SELECT_1: return "Сброс";
    case CS_ME_SELECT_2: case CS_RIVAL_SELECT: return "Захват";
    case CS_RIVAL_GET: case CS_ME_GET: return "Вытягивание";
    case CS_RESULTS: return "Итоги";
    default: return "";
    }
}

static const char *turn_name(void)
{
    switch (state) {
    case CS_ME_DEFEND_1: case CS_ME_DEFEND_2: case CS_ME_GET: case CS_ME_SELECT_1: case CS_ME_SELECT_2:
        return "Твой";
    case CS_RIVAL_DEFEND: case CS_RIVAL_GET: case CS_RIVAL_SELECT: return "Чужой";
    case CS_RESULTS: return "---";
    default: return "";
    }
}

static const char *hint(void)
{
    if (!ask_mask) return "Соперник думает…";
    switch (state) {
    case CS_RIVAL_SELECT: return "Выбери карту, которую заберёт соперник";
    case CS_ME_DEFEND_1: return "Защищай карту: выбери карту для перестановки или «Отдать»";
    case CS_ME_DEFEND_2: return "Выбери, с какой картой поменять (та же — отмена)";
    case CS_ME_SELECT_2: return "Выбери карту соперника";
    default: return "";
    }
}

void cards_draw_bottom(void)
{
    animate();
    u32 white = C2D_Color32(240, 240, 235, 255), dim = C2D_Color32(170, 170, 170, 255);
    u32 hl = C2D_Color32(255, 190, 70, 255);
    Hit h[2 * N + 2];
    int nh = ask_mask ? hits(h) : 0;
    int cur_ans = (nh && cursor >= 0 && cursor < nh) ? h[cursor].ans : -1;

    for (int row = 0; row < 2; row++) {
        Card *set = row ? my : rv;
        for (int i = 0; i < N; i++) {
            const Card *c = &set[i];
            int ans = row ? ANS_MY(i) : ANS_RIVAL(i);
            float x = B_OX + i * B_DX, y = (row ? B_MY_Y : B_RIVAL_Y) + c->dy * BK;
            if (ans == cur_ans) C2D_DrawRectSolid(x - 2, y - 2, 0.4f, 210 * BK + 4, 315 * BK + 4, hl);
            bool gray = !clickable(ans);
            if (c->v == 0)
                C2D_DrawRectSolid(x, y, 0.5f, 210 * BK, 315 * BK, C2D_Color32(255, 255, 255, gray ? 20 : 50));
            draw_card(c, x, y, 210 * BK, gray);
            if (c->interesting)
                C2D_DrawTriangle(x + 21, row ? y - 3 : y + 66, hl, x + 15, row ? y - 10 : y + 73, hl,
                                 x + 27, row ? y - 10 : y + 73, hl, 0.6f);
        }
    }

    // middle panel
    float py = 80;
    if (ava_body >= 0) {
        draw_img(ava_body, 6, py, 48, false, C2D_Color32(255, 255, 255, 255));
        draw_img(ava_emo, 6, py, 48, false, C2D_Color32(255, 255, 255, 255));
    }
    text(script_str(S, rival_name), 60, py, 0.55f, white, false);
    char line[96];
    snprintf(line, sizeof line, "Ход: %s, фаза: %s", turn_name(), phase_name());
    text(line, 60, py + 18, 0.42f, dim, false);
    snprintf(line, sizeof line, "Кругов: %d, обменов: %s", cycles_left,
             changes_left ? (char[2]){(char)('0' + changes_left), 0} : "---");
    text(line, 60, py + 32, 0.42f, dim, false);

    if (state == CS_RESULTS && ask_mask & CL_OK) {
        const char *r = result == CS_WIN ? "Победа!" : result == CS_DRAW ? "Ничья" : "Поражение";
        C2D_DrawRectSolid(110, 132, 0.5f, 100, 30, cur_ans == ANS_OK ? hl : C2D_Color32(60, 60, 80, 255));
        text(r, 160, 135, 0.65f, white, true);
        return;
    }
    char hb[160];
    snprintf(hb, sizeof hb, "%s", hint());
    gui_wrap(GF_MAIN, hb, 0.4f, 190);
    gui_text(GF_MAIN, hb, 60, 116, 0.6f, 0.4f, C2D_Color32(220, 215, 170, 255), C2D_Color32(0, 0, 0, 200), 0);
    if (clickable(ANS_END)) {
        C2D_DrawRectSolid(60, 146, 0.5f, 110, 22, cur_ans == ANS_END ? hl : C2D_Color32(60, 60, 80, 255));
        text("Отдать (X)", 115, 149, 0.48f, white, true);
    }
    // the card under the cursor, big enough to see
    if (cur_ans >= 0 && cur_ans < ANS_END) {
        const Card *c = cur_ans >= 10 ? &rv[cur_ans - 10] : &my[cur_ans];
        if (c->v) {
            if (!(face_up(c) && draw_img(tex_card[c->v][c->suit], 256, 74, 58, false, C2D_Color32(255, 255, 255, 255))))
                draw_card(c, 256, 74, 58, false);
        }
    }
}
