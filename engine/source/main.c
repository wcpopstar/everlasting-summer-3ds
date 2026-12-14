// Everlasting Summer 3DS — engine main loop: VM, UI, saves, camp map
#include <3ds.h>
#include <citro2d.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#include "audio.h"
#include "gallery.h"
#include "gui.h"
#include "cards.h"
#include "movie.h"
#include "scene.h"
#include "script.h"

#define DATA_ROOT "sdmc:/es3ds"
#define DATA_VERSION 1  // keep in sync with tools/es3ds_build.py
#define SAVE_DIR DATA_ROOT "/saves"
#define BOT_W 320
#define BOT_H 240
#define NSLOTS 9   // slot 0 = autosave

// ------------------------------------------------------------------ state
typedef enum { W_NONE, W_SAY, W_PAUSE, W_TRANS, W_MENU, W_CHAPTER, W_MAP, W_END, W_CARDS, W_MOVIE } WaitKind;
typedef enum { UI_GAME, UI_TITLE, UI_PAUSE, UI_SAVE, UI_LOAD, UI_HISTORY, UI_SETTINGS, UI_GALLERY } UiMode;

static Script S;
static SceneState cur, shown;
static int32_t *vars;
static uint8_t *var_persist;  // 1 = "persistent.*": kept across playthroughs
static int32_t *persist_vals;
static void persist_save(void);
static int pc, resume_pc, cards_pc, cards_setup_pc, cards_setup_csp;
static int callstack[64], csp;
static int time_of_day;
static bool nvl_mode, window_on = true;
static WaitKind wstate = W_NONE;
static UiMode ui = UI_TITLE;
static u64 wait_until;
static bool wait_hard;
static int pending_trans = -2;  // -2 none, >=0 transition to start at next frame
static bool skipping;
static bool skip_mode;  // skip toggled by the leaf button (holding R/B skips too)
static int at_fast;  // autotest fast mode (see autotest_step)

// player settings (sdmc:/es3ds/config.txt)
static struct { int text_speed, auto_speed, music, sound, skip_all; } cfg = {1, 2, 10, 10, 0};
static const float cps_table[5] = {25, 45, 70, 120, 0};  // 0 = whole line at once
static const char *speed_names[5] = {"медленно", "нормально", "быстро", "очень быстро", "мгновенно"};
static const char *auto_names[5] = {"очень медленно", "медленно", "нормально", "быстро", "очень быстро"};
static const float auto_mult[5] = {1.9f, 1.4f, 1.0f, 0.7f, 0.45f};
static bool auto_on;
static float auto_wait;  // ms the current finished segment has been on screen

// read lines (text hashes of every line ever shown): skip stops at unread text
static uint32_t *seen;
static int seen_n, seen_cap, cur_say = -1;
static bool seen_dirty;

// backlog
#define HIST_MAX 120
static struct { int who; char *text; } hist[HIST_MAX];
static int hist_n, hist_scroll;

// say state
static char say_buf[4096];  // text with \x01 at {w}, word-wrapped for the bottom screen
static char say_raw[4096];  // same, not wrapped (history / NVL keep their own wrapping)
static int say_len, say_shown, say_seg_start, say_seg_end, say_who;
static float say_acc;

// nvl history
#define NVL_MAX 16
static struct { int who; char *text; } nvl_lines[NVL_MAX];
static int nvl_n;

// choice menu (also used by the card game stub)
#define MENU_MAX 12
static struct { int text; int target; } menu_items[MENU_MAX];
static int menu_n, menu_sel;
static const char *menu_caption;

// chapter / notify overlay
static char chapter_title[128], save_title[64];
static u64 chapter_start;
static char notify_text[128];
static u64 notify_until;

// scrolling ending credits (widgetoverlay text over the ending slideshow)
static int credits_text = -1, credits_ms, credits_y0, credits_y1;
static u64 credits_start;

// camp map
#define MAX_ZONES 32
static int zone_label[MAX_ZONES], zone_avail[MAX_ZONES], zone_been[MAX_ZONES], zone_chibi[MAX_ZONES];
static int map_current, map_sel, map_show_pc;

// looping audio (restored on load)
#define MAX_PLAYING 8
static struct { int chan, file, loop; } playing[MAX_PLAYING];

// ui
static int ui_sel;
static UiMode ui_back;
static struct { bool used; char title[64], text[96], date[24]; } slot_info[NSLOTS];

static C2D_Font font;
static C2D_TextBuf tbuf;

static FILE *g_log;
#define LOG(...) do { if (g_log) { fprintf(g_log, __VA_ARGS__); fflush(g_log); } } while (0)

// ------------------------------------------------------------------ helpers
static int utf8_next(const char *s, int i)
{
    unsigned char c = (unsigned char)s[i];
    if (!c) return i;
    int n = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : 4;
    int k = 1;
    while (k < n && s[i + k]) k++;  // never step over the terminator of a cut sequence
    return i + k;
}

// strip {i} {b} {/i} ... ; {w} -> \x01
static void prepare_text(const char *src, char *dst, int cap)
{
    int o = 0;
    for (const char *p = src; *p && o < cap - 1;) {
        if (*p == '{') {
            if (p[1] == '{') { dst[o++] = '{'; p += 2; continue; }
            const char *e = strchr(p, '}');
            if (e) {
                if (p[1] == 'w' && (p[2] == '}' || p[2] == '=')) dst[o++] = '\x01';
                p = e + 1;
                continue;
            }
        }
        if (*p == '\\' && p[1] == 'n') { dst[o++] = '\n'; p += 2; continue; }
        dst[o++] = *p++;
    }
    dst[o] = 0;
}

static void copy_visible(const char *src, int len, char *dst)
{
    int o = 0;
    for (int i = 0; i < len && src[i]; i++)
        if (src[i] != '\x01') dst[o++] = src[i];
    dst[o] = 0;
}

static void seg_end_from(int start)
{
    const char *m = strchr(say_buf + start, '\x01');
    say_seg_end = m ? (int)(m - say_buf) : say_len;
}

static void nvl_push(int who, const char *text)
{
    if (nvl_n == NVL_MAX) {
        free(nvl_lines[0].text);
        memmove(&nvl_lines[0], &nvl_lines[1], sizeof(nvl_lines[0]) * (NVL_MAX - 1));
        nvl_n--;
    }
    nvl_lines[nvl_n].who = who;
    nvl_lines[nvl_n].text = strdup(text);
    nvl_n++;
}

static void nvl_clear(void)
{
    for (int i = 0; i < nvl_n; i++) free(nvl_lines[i].text);
    nvl_n = 0;
}

static void commit_scene(void) { shown = cur; }

static bool word_in(const char *words, const char *w)
{
    char pat[64], padded[200];
    snprintf(pat, sizeof pat, " %s ", w);
    snprintf(padded, sizeof padded, " %s ", words);
    return strstr(padded, pat) != NULL;
}

static int resolve_attr_image(int32_t tag, const char *attrs)
{
    // Ren'Py-like attribute lookup: all requested words must be present
    const char *tagname = script_str(&S, tag);
    const Shown *old = scene_find(&cur, tag);
    const char *oldname = old ? script_str(&S, S.images[old->img].name) : "";
    size_t tl = strlen(tagname);
    int best = -1, best_score = -100000;
    for (int i = 0; i < S.nimages; i++) {
        const char *nm = script_str(&S, S.images[i].name);
        if (strncmp(nm, tagname, tl) || (nm[tl] != ' ' && nm[tl] != 0)) continue;
        bool ok = true;
        int nreq = 0;
        char tmp[128];
        snprintf(tmp, sizeof tmp, "%s", attrs);
        for (char *w = strtok(tmp, " "); w; w = strtok(NULL, " ")) {
            nreq++;
            if (!word_in(nm, w)) { ok = false; break; }
        }
        if (!ok) continue;
        int words = 1;
        for (const char *c = nm; *c; c++) words += *c == ' ';
        int score = -(words - nreq) * 10;
        char tmp2[160];
        snprintf(tmp2, sizeof tmp2, "%s", nm);
        for (char *w = strtok(tmp2, " "); w; w = strtok(NULL, " "))
            if (word_in(oldname, w)) score += 3;
        if (score > best_score) { best_score = score; best = i; }
    }
    return best;
}

static const char *chan_str(int id) { return script_str(&S, id); }

static void track_play(int chan, int file, int loop)
{
    int fr = -1;
    for (int i = 0; i < MAX_PLAYING; i++) {
        if (playing[i].chan == chan) { fr = i; break; }
        if (playing[i].chan < 0 && fr < 0) fr = i;
    }
    if (fr < 0) return;
    if (file < 0 || !loop) {
        playing[fr].chan = -1;
        return;
    }
    playing[fr].chan = chan;
    playing[fr].file = file;
    playing[fr].loop = loop;
}

static void play_file(int chan, int file, int fadein, int loop)
{
    char path[256];
    snprintf(path, sizeof path, "%s/%s", DATA_ROOT, script_str(&S, file));
    audio_play(chan_str(chan), path, fadein, loop);
    track_play(chan, file, loop);
    if (!strcmp(chan_str(chan), "music")) gallery_mark_music(script_str(&S, file));
}

static void map_reset_all(bool avail)
{
    for (int i = 0; i < MAX_ZONES; i++) {
        zone_label[i] = -1;
        zone_avail[i] = avail;
        zone_been[i] = 0;
        zone_chibi[i] = -1;
    }
}

// ------------------------------------------------------------------ VM
static bool seen_has(uint32_t h);
static void start_say(int who, const char *text)
{
    cur_say = -1;
    if (S.nsay > 0) {  // OP_SAY at resume_pc: is it a line of the script (not "nothing here" on the map)?
        int lo = 0, hi = S.nsay - 1;
        while (lo <= hi) {
            int mid = (lo + hi) / 2;
            if (S.says[mid] == resume_pc) { cur_say = mid; break; }
            if (S.says[mid] < resume_pc) lo = mid + 1; else hi = mid - 1;
        }
    }
    auto_wait = 0;
    prepare_text(text, say_raw, sizeof say_raw);
    memcpy(say_buf, say_raw, sizeof say_buf);
    gui_wrap(GF_MAIN, say_buf, 0.55f, 296);  // = TXT_SCALE, DLG_TEXT_W: words never jump lines while typing
    say_len = strlen(say_buf);
    say_shown = 0;
    say_seg_start = 0;
    say_acc = 0;
    say_who = who;
    seg_end_from(0);
    wstate = W_SAY;
    commit_scene();
}

static void autosave(void);
static void seen_save(void);

// ------------------------------------------------------------------ read-ahead
// While the player reads, the images of the next few lines are loaded from the SD card
// (one file per frame), so a new background or sprite does not stall the transition.
#define PF_MAX 8
static int pf_pc = -1, pf_n, pf_img[PF_MAX];

static void prefetch_scan(void)
{
    const int32_t *C = S.code;
    int p = pc, sp = csp, says = 0;
    int stack[64];
    memcpy(stack, callstack, sizeof(int) * csp);
    pf_n = 0;
    for (int budget = 0; budget < 800 && pf_n < PF_MAX && says < 6; budget++) {
        if (p < 0 || p >= S.ncode) return;
        int op = C[p++];
        switch (op) {
        case OP_SAY: p += 2; says++; break;
        case OP_SHOW: case OP_SHOW_ATTR: {
            int32_t tag = C[p], img = C[p + 1];
            if (op == OP_SHOW_ATTR) img = resolve_attr_image(tag, script_str(&S, img));
            p += 9;
            bool dup = false;
            for (int i = 0; i < pf_n; i++) dup |= pf_img[i] == img;
            if (img >= 0 && !dup) pf_img[pf_n++] = img;
            break;
        }
        case OP_NOP: case OP_SCENE: case OP_NVL_CLEAR: case OP_MAP_DISABLE_ALL: case OP_MAP_ENABLE_ALL:
        case OP_MAP_RESET_CURRENT: case OP_MAP_DISABLE_CURRENT: break;
        case OP_HIDE: case OP_WITH: case OP_WINDOW: case OP_TIMEOFDAY: case OP_SPRITETIME: case OP_MODE:
        case OP_UNSUPPORTED: case OP_NOTIFY: case OP_MAP_RESET_ZONE: case OP_MAP_ENABLE_EMPTY: p += 1; break;
        case OP_STOP: case OP_PAUSE: case OP_SET: case OP_CHAPTER: case OP_VOLUME: case OP_MAP_SET_ZONE:
        case OP_MAP_SET_CHIBI: p += 2; break;
        case OP_PLAY: case OP_CREDITS: p += 4; break;
        case OP_CARDS_SETUP: p += 5 + 4 * C[p + 4]; break;
        case OP_JUMP: p = C[p]; break;
        case OP_CALL:
            if (sp < 64) stack[sp++] = p + 1;
            p = C[p];
            break;
        case OP_RET:
            if (sp <= 0) return;
            p = stack[--sp];
            break;
        case OP_JZ:  // with today's variables: good enough for a guess
            p = script_eval(&S, C[p], vars) ? p + 2 : C[p + 1];
            break;
        default: return;  // menu, map, cards, movie, end: the way on is not known
        }
    }
}

static void prefetch_tick(void)
{
    if (ui != UI_GAME || skipping || scene_transition_active()) return;
    bool idle = (wstate == W_SAY && say_shown >= say_len) || (wstate == W_PAUSE && !wait_hard) ||
                wstate == W_MENU;
    if (!idle) return;
    if (pc != pf_pc) {
        pf_pc = pc;
        prefetch_scan();
    }
    for (int i = 0; i < pf_n; i++)
        if (scene_prefetch(pf_img[i], 0)) return;  // one file per frame
}

static void vm_run(void)
{
    const int32_t *C = S.code;
    for (int budget = 0; budget < 20000 && wstate == W_NONE; budget++) {
        if (pc < 0 || pc >= S.ncode) { wstate = W_END; return; }
        int op_pc = pc;
        int op = C[pc++];
        switch (op) {
        case OP_NOP: break;
        case OP_SAY: {
            int who = C[pc++], what = C[pc++];
            resume_pc = op_pc;
            start_say(who, script_str(&S, what));
            return;
        }
        case OP_SCENE: scene_clear(&cur); break;
        case OP_SHOW: case OP_SHOW_ATTR: {
            int32_t tag = C[pc++], img = C[pc++];
            int32_t pos[4] = {C[pc], C[pc + 1], C[pc + 2], C[pc + 3]};
            pc += 4;
            int32_t behind = C[pc++], z = C[pc++], atl = C[pc++];
            if (op == OP_SHOW_ATTR) {
                const char *attrs = script_str(&S, img);
                img = resolve_attr_image(tag, attrs);
                if (img < 0) { LOG("show_attr fail %s\n", attrs); break; }
            }
            scene_show(&cur, tag, img, pos, behind, z, atl);
            gallery_mark(img);
            break;
        }
        case OP_HIDE: scene_hide(&cur, C[pc++]); break;
        case OP_WITH: {
            int tr = C[pc++];
            if (tr < 0 || skipping) {
                commit_scene();
            } else {
                scene_preload(&cur);
                pending_trans = tr;
                wstate = W_TRANS;
                resume_pc = pc;
                return;
            }
            break;
        }
        case OP_PLAY: {
            int ch = C[pc++], file = C[pc++], fadein = C[pc++], loop = C[pc++];
            play_file(ch, file, fadein, loop);
            break;
        }
        case OP_STOP: {
            int ch = C[pc++], fo = C[pc++];
            audio_stop(chan_str(ch), fo);
            track_play(ch, -1, 0);
            break;
        }
        case OP_PAUSE: {
            int ms = C[pc++], hard = C[pc++];
            commit_scene();
            wstate = W_PAUSE;
            auto_wait = 0;
            resume_pc = pc;
            wait_hard = hard && ms >= 0;
            wait_until = ms >= 0 ? osGetTime() + ms : U64_MAX;
            return;
        }
        case OP_WINDOW: window_on = C[pc++]; break;
        case OP_NVL_CLEAR: nvl_clear(); break;
        case OP_MOVIE: {
            char path[160];
            snprintf(path, sizeof path, DATA_ROOT "/%s", script_str(&S, C[pc++]));
            if (!movie_start(path)) { LOG("movie missing %s\n", path); break; }
            resume_pc = op_pc;
            wstate = W_MOVIE;
            skipping = false;
            skip_mode = false;
            return;
        }
        case OP_CARDS_SETUP: {
            cards_setup_pc = op_pc;  // saves made mid-game restart the deal from here
            cards_setup_csp = csp;
            cards_setup(&C[pc]);
            pc += 5 + 4 * C[pc + 4];
            break;
        }
        case OP_CARDS:
            // renpy.scene('master') each pass of cards_gameloop: table is drawn as underlay
            cards_enter();
            cards_pc = op_pc;
            scene_clear(&cur);
            commit_scene();
            resume_pc = op_pc;
            wstate = W_CARDS;
            skipping = false;
            skip_mode = false;
            return;
        case OP_MENU: {
            int n = C[pc++];
            menu_n = 0;
            for (int i = 0; i < n; i++) {
                int text = C[pc++], cond = C[pc++], target = C[pc++];
                if (menu_n < MENU_MAX && (cond < 0 || script_eval(&S, cond, vars))) {
                    menu_items[menu_n].text = text;
                    menu_items[menu_n].target = target;
                    menu_n++;
                }
            }
            if (menu_n == 0) break;
            menu_caption = NULL;
            menu_sel = 0;
            resume_pc = op_pc;
            commit_scene();
            wstate = W_MENU;
            skipping = false;
            skip_mode = false;
            return;
        }
        case OP_JUMP: pc = C[pc]; break;
        case OP_CALL:
            if (csp < 64) callstack[csp++] = pc + 1;
            pc = C[pc];
            break;
        case OP_RET:
            if (csp > 0) pc = callstack[--csp];
            else { wstate = W_END; return; }
            break;
        case OP_JZ: {
            int e = C[pc++], target = C[pc++];
            if (!script_eval(&S, e, vars)) pc = target;
            break;
        }
        case OP_SET: {
            int v = C[pc++], e = C[pc++];
            if (v >= 0 && v < S.nvars) {
                vars[v] = script_eval(&S, e, vars);
                if (var_persist[v] && persist_vals[v] != vars[v]) {
                    persist_vals[v] = vars[v];
                    persist_save();
                    LOG("persistent %s=%ld\n", script_str(&S, S.vars[v * 2]), (long)vars[v]);
                }
            }
            break;
        }
        case OP_TIMEOFDAY: time_of_day = C[pc++] & 3; break;
        case OP_SPRITETIME: g_sprite_time = C[pc++] & 3; break;
        case OP_CHAPTER: {
            int day = C[pc++], title = C[pc++];
            scene_clear(&cur);
            commit_scene();
            nvl_clear();
            snprintf(save_title, sizeof save_title, "%s", script_str(&S, title));
            if (day > 0) snprintf(chapter_title, sizeof chapter_title, "День %d\n%s", day, script_str(&S, title));
            else snprintf(chapter_title, sizeof chapter_title, "%s", script_str(&S, title));
            chapter_start = osGetTime();
            wstate = W_CHAPTER;
            resume_pc = pc;
            autosave();
            return;
        }
        case OP_MODE: nvl_mode = C[pc++]; nvl_clear(); break;
        case OP_UNSUPPORTED: LOG("unsupported: %s\n", script_str(&S, C[pc++])); break;
        case OP_VOLUME: {
            int ch = C[pc++], v = C[pc++];
            audio_set_volume(chan_str(ch), v / 1000.0f);
            break;
        }
        case OP_NOTIFY:
            snprintf(notify_text, sizeof notify_text, "%s", script_str(&S, C[pc++]));
            notify_until = osGetTime() + 3000;
            break;
        case OP_CREDITS:
            credits_text = C[pc];
            credits_ms = C[pc + 1];
            credits_y0 = C[pc + 2];
            credits_y1 = C[pc + 3];
            credits_start = osGetTime();
            pc += 4;
            break;
        case OP_END: wstate = W_END; return;
        // ---- camp map
        case OP_MAP_DISABLE_ALL: map_reset_all(false); break;
        case OP_MAP_ENABLE_ALL: map_reset_all(true); break;
        case OP_MAP_SET_ZONE: {
            int z = C[pc++], target = C[pc++];
            if (z >= 0 && z < MAX_ZONES) { zone_label[z] = target; zone_avail[z] = 1; }
            break;
        }
        case OP_MAP_RESET_ZONE: {
            int z = C[pc++];
            if (z >= 0 && z < MAX_ZONES) { zone_label[z] = -1; zone_avail[z] = 0; zone_been[z] = 0; }
            break;
        }
        case OP_MAP_ENABLE_EMPTY: {
            int z = C[pc++];
            if (z >= 0 && z < MAX_ZONES) { zone_label[z] = -1; zone_avail[z] = 1; }
            break;
        }
        case OP_MAP_RESET_CURRENT: zone_label[map_current] = -1; zone_avail[map_current] = 1; break;
        case OP_MAP_DISABLE_CURRENT: zone_avail[map_current] = 0; break;
        case OP_MAP_SET_CHIBI: {
            int z = C[pc++], c = C[pc++];
            if (z >= 0 && z < MAX_ZONES) zone_chibi[z] = c;
            break;
        }
        case OP_MAP_SHOW: {
            map_show_pc = op_pc;
            resume_pc = op_pc;
            scene_clear(&cur);
            commit_scene();
            map_sel = -1;
            for (int i = 0; i < S.nzones; i++)
                if (zone_avail[i]) { map_sel = i; break; }
            wstate = W_MAP;
            skipping = false;
            skip_mode = false;
            return;
        }
        default:
            LOG("bad opcode %d at %d\n", op, pc - 1);
            wstate = W_END;
            return;
        }
    }
}

// ------------------------------------------------------------------ saves
// Save format v2: everything by name, so saves survive rebuilds of script.bin.
// Same build (hash): exact resume. Other build: position re-found by the text of the
// current line (label + ordinal of the line inside it), call frames likewise.
#define SAVE_MAGIC 0x32535345  // "ESS2"
#define NAME_LEN 48

typedef struct { char label[NAME_LEN]; s32 ord; u32 hash; } SayAnchor;

typedef struct {
    char tag[32], img[64];
    float xpos, xanchor, ypos, yanchor, zoom, alpha;
    s32 zorder, atl;
    u32 shown_ms, atl_ms;  // elapsed animation time
} SaveShown;

typedef struct {
    u32 magic, hash;
    s64 when;
    char title[64], text[96];
    s32 pc, csp, callstack[64];  // exact position (valid when hash matches)
    SayAnchor at;                // resume: last line at or before pc
    SayAnchor frames[64];        // call frames: first line at or after the return address
    s32 time_of_day, sprite_time, nvl, window, map_current;
    s32 nshown;
    SaveShown shown[MAX_SHOWN];
    struct { char chan[16], file[112]; s32 loop; } playing[MAX_PLAYING];
    struct { char key[24], label[NAME_LEN], chibi[24]; s32 avail, been; } zones[MAX_ZONES];
    s32 nvars;  // followed by nvars x (char name[NAME_LEN], s32 value)
} SaveHeader;

static void slot_path(int slot, char *out, size_t n)
{
    if (slot == 0) snprintf(out, n, SAVE_DIR "/auto.sav");
    else snprintf(out, n, SAVE_DIR "/slot%d.sav", slot);
}

// copy at most cap-1 bytes without cutting a UTF-8 sequence, add "…" when shortened
static void copy_utf8(char *dst, size_t cap, const char *a, const char *b)
{
    size_t n = 0;
    const char *parts[2] = {a, b ? b : ""};
    bool cut = false;
    for (int k = 0; k < 2 && !cut; k++)
        for (const char *p = parts[k]; *p; p++) {
            if (n + 1 >= cap - 3) { cut = true; break; }  // keep room for "…"
            dst[n++] = *p;
        }
    if (cut) {
        // the next source byte was not copied: back up to the start of the last (maybe partial) char
        while (n > 0 && ((unsigned char)dst[n - 1] & 0xC0) == 0x80) n--;
        if (n > 0 && ((unsigned char)dst[n - 1] & 0x80)) n--;
        memcpy(dst + n, "\xE2\x80\xA6", 3);
        n += 3;
    }
    dst[n] = 0;
}

static void name_copy(char *dst, size_t cap, const char *src) { snprintf(dst, cap, "%s", src); }

// index of the SAY at or before (dir < 0) / at or after (dir > 0) pc in S.says, -1 if none
static int say_index(int pc, int dir)
{
    int lo = 0, hi = S.nsay - 1, best = -1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (S.says[mid] <= pc) { if (dir < 0) best = mid; lo = mid + 1; }
        else { if (dir > 0) best = mid; hi = mid - 1; }
    }
    if (dir > 0 && best < 0 && lo < S.nsay) best = lo;
    if (dir > 0 && lo > 0 && S.says[lo - 1] == pc) best = lo - 1;
    return best;
}

static void make_anchor(SayAnchor *a, int pc, int dir)
{
    memset(a, 0, sizeof *a);
    a->ord = -1;
    int si = say_index(pc, dir);
    if (si < 0) return;
    int spc = S.says[si];
    int li = script_label_at(&S, spc);
    if (li < 0) return;
    name_copy(a->label, sizeof a->label, script_str(&S, S.labels[li * 2]));
    int lpc = S.labels[li * 2 + 1];
    a->ord = 0;
    for (int k = si - 1; k >= 0 && S.says[k] >= lpc; k--) a->ord++;
    a->hash = script_str_hash(&S, S.code[spc + 2]);
}

// find the anchored line in this build; returns its pc or -1
static int resolve_anchor(const SayAnchor *a)
{
    if (a->ord < 0 || !a->label[0]) return -1;
    int lpc = script_label(&S, a->label);
    if (lpc < 0) return -1;
    int first = say_index(lpc, +1);
    if (first < 0) return lpc;
    int best = -1, best_d = 1 << 30;
    for (int k = first; k < S.nsay; k++) {
        int li = script_label_at(&S, S.says[k]);
        if (li < 0 || S.labels[li * 2 + 1] != lpc) break;  // left the label
        if (script_str_hash(&S, S.code[S.says[k] + 2]) != a->hash) continue;
        int d = abs((k - first) - a->ord);
        if (d < best_d) { best_d = d; best = S.says[k]; }
    }
    return best >= 0 ? best : lpc;  // line gone: start of its label
}

static const char *label_name_at_pc(int pc)  // exact label target (map zones), "" if none
{
    for (int i = 0; i < S.nlabels; i++)
        if (S.labels[i * 2 + 1] == pc) return script_str(&S, S.labels[i * 2]);
    return "";
}

static bool save_game(int slot)
{
    if (ui == UI_TITLE || wstate == W_END) return false;
    mkdir(SAVE_DIR, 0777);
    static SaveHeader h;
    memset(&h, 0, sizeof h);
    h.magic = SAVE_MAGIC;
    h.hash = S.hash;
    h.when = time(NULL);
    h.pc = cards_active() ? cards_setup_pc : resume_pc;
    h.csp = cards_active() ? cards_setup_csp : csp;
    memcpy(h.callstack, callstack, sizeof callstack);
    make_anchor(&h.at, h.pc, -1);
    for (int i = 0; i < h.csp && i < 64; i++) make_anchor(&h.frames[i], callstack[i], +1);
    h.time_of_day = time_of_day;
    h.sprite_time = g_sprite_time;
    h.nvl = nvl_mode;
    h.window = window_on;
    h.map_current = map_current;

    u64 now = osGetTime();
    for (int i = 0; i < cur.n; i++) {
        const Shown *it = &cur.items[i];
        if (it->img < 0 || it->img >= S.nimages) continue;
        SaveShown *o = &h.shown[h.nshown++];
        name_copy(o->tag, sizeof o->tag, script_str(&S, it->tag));
        name_copy(o->img, sizeof o->img, script_str(&S, S.images[it->img].name));
        o->xpos = it->xpos; o->xanchor = it->xanchor; o->ypos = it->ypos; o->yanchor = it->yanchor;
        o->zoom = it->zoom; o->alpha = it->alpha;
        o->zorder = it->zorder;
        o->atl = it->atl;
        o->shown_ms = (u32)(now - it->shown_at);
        o->atl_ms = it->atl >= 0 ? (u32)(now - it->atl_start) : 0;
    }
    for (int i = 0; i < MAX_PLAYING; i++) {
        if (playing[i].chan < 0) continue;
        name_copy(h.playing[i].chan, sizeof h.playing[i].chan, script_str(&S, playing[i].chan));
        name_copy(h.playing[i].file, sizeof h.playing[i].file, script_str(&S, playing[i].file));
        h.playing[i].loop = playing[i].loop;
    }
    for (int i = 0; i < S.nzones && i < MAX_ZONES; i++) {
        name_copy(h.zones[i].key, sizeof h.zones[i].key, script_str(&S, S.zones[i * 6]));
        if (zone_label[i] >= 0) name_copy(h.zones[i].label, NAME_LEN, label_name_at_pc(zone_label[i]));
        if (zone_chibi[i] >= 0 && zone_chibi[i] < S.nchibi)
            name_copy(h.zones[i].chibi, sizeof h.zones[i].chibi, script_str(&S, S.chibi[zone_chibi[i] * 2]));
        h.zones[i].avail = zone_avail[i];
        h.zones[i].been = zone_been[i];
    }

    snprintf(h.title, sizeof h.title, "%s", save_title[0] ? save_title : "Пролог");
    if (wstate == W_SAY) {
        char vis[4096];
        copy_visible(say_buf, say_len, vis);
        copy_utf8(h.text, sizeof h.text, vis, NULL);
    } else if (wstate == W_MAP) {
        snprintf(h.text, sizeof h.text, "Карта лагеря");
    } else if (cards_active()) {
        snprintf(h.text, sizeof h.text, "Карточный турнир (партия начнётся заново)");
    }
    h.nvars = S.nvars;

    // write to a temp file, then rename: a crash or power-off never corrupts a slot
    char path[64], tmp[72];
    slot_path(slot, path, sizeof path);
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE *f = fopen(tmp, "wb");
    if (!f) return false;
    bool ok = fwrite(&h, sizeof h, 1, f) == 1;
    for (int i = 0; i < S.nvars && ok; i++) {
        char name[NAME_LEN] = {0};
        name_copy(name, sizeof name, script_str(&S, S.vars[i * 2]));
        ok = fwrite(name, sizeof name, 1, f) == 1 && fwrite(&vars[i], sizeof(int32_t), 1, f) == 1;
    }
    ok = (fclose(f) == 0) && ok;
    if (ok) {
        remove(path);
        ok = rename(tmp, path) == 0;
    }
    if (!ok) remove(tmp);
    return ok;
}

static void autosave(void)
{
    save_game(0);
    seen_save();
    gallery_save();
}

void cards_log(const char *fmt, ...)
{
    if (!g_log) return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(g_log, fmt, ap);
    va_end(ap);
    fflush(g_log);
}

// ------------------------------------------------------------------ persistent flags
#define PERSIST_PATH DATA_ROOT "/persistent.txt"

static void persist_init(void)
{
    var_persist = calloc(S.nvars + 1, 1);
    persist_vals = calloc(S.nvars + 1, sizeof(int32_t));
    for (int i = 0; i < S.nvars; i++)
        var_persist[i] = !strncmp(script_str(&S, S.vars[i * 2]), "persistent.", 11);
    FILE *f = fopen(PERSIST_PATH, "r");
    if (!f) return;
    char line[160];
    while (fgets(line, sizeof line, f)) {
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = 0;
        for (int i = 0; i < S.nvars; i++)
            if (var_persist[i] && !strcmp(script_str(&S, S.vars[i * 2]), line))
                persist_vals[i] = atol(eq + 1);
    }
    fclose(f);
}

static void persist_save(void)
{
    // temp file + rename: endings progress survives a crash or power-off mid-write
    FILE *f = fopen(PERSIST_PATH ".tmp", "w");
    if (!f) return;
    bool ok = true;
    for (int i = 0; i < S.nvars; i++)
        if (var_persist[i] && fprintf(f, "%s=%ld\n", script_str(&S, S.vars[i * 2]), (long)persist_vals[i]) < 0)
            ok = false;
    if (fclose(f) != 0) ok = false;
    if (ok) {
        remove(PERSIST_PATH);
        rename(PERSIST_PATH ".tmp", PERSIST_PATH);
    } else {
        remove(PERSIST_PATH ".tmp");
    }
}

// ------------------------------------------------------------------ settings
#define CONFIG_PATH DATA_ROOT "/config.txt"

static int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

static void config_apply(void) { audio_set_master(cfg.music / 10.0f, cfg.sound / 10.0f); }

static void config_load(void)
{
    FILE *f = fopen(CONFIG_PATH, "r");
    if (f) {
        char line[64];
        int v;
        while (fgets(line, sizeof line, f)) {
            if (sscanf(line, "text_speed=%d", &v) == 1) cfg.text_speed = clampi(v, 0, 4);
            else if (sscanf(line, "auto_speed=%d", &v) == 1) cfg.auto_speed = clampi(v, 0, 4);
            else if (sscanf(line, "music=%d", &v) == 1) cfg.music = clampi(v, 0, 10);
            else if (sscanf(line, "sound=%d", &v) == 1) cfg.sound = clampi(v, 0, 10);
            else if (sscanf(line, "skip_all=%d", &v) == 1) cfg.skip_all = !!v;
        }
        fclose(f);
    }
    config_apply();
}

static void config_save(void)
{
    FILE *f = fopen(CONFIG_PATH ".tmp", "w");
    if (!f) return;
    fprintf(f, "text_speed=%d\nauto_speed=%d\nmusic=%d\nsound=%d\nskip_all=%d\n", cfg.text_speed,
            cfg.auto_speed, cfg.music, cfg.sound, cfg.skip_all);
    if (fclose(f) == 0) {
        remove(CONFIG_PATH);
        rename(CONFIG_PATH ".tmp", CONFIG_PATH);
    }
}

// ------------------------------------------------------------------ read lines
// sorted text hashes: independent of the script build, so updates keep the read state
#define SEEN_PATH DATA_ROOT "/seen.bin"
#define SEEN_MAGIC 0x31534553  // "ESS1"

static bool seen_has(uint32_t h)
{
    int lo = 0, hi = seen_n - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (seen[mid] == h) return true;
        if (seen[mid] < h) lo = mid + 1; else hi = mid - 1;
    }
    return false;
}

static void seen_add(uint32_t h)
{
    int lo = 0, hi = seen_n;
    while (lo < hi) {
        int mid = (lo + hi) / 2;
        if (seen[mid] < h) lo = mid + 1; else hi = mid;
    }
    if (lo < seen_n && seen[lo] == h) return;
    if (seen_n == seen_cap) {
        int cap = seen_cap ? seen_cap * 2 : 4096;
        uint32_t *n = realloc(seen, cap * sizeof *n);
        if (!n) return;
        seen = n;
        seen_cap = cap;
    }
    memmove(&seen[lo + 1], &seen[lo], (seen_n - lo) * sizeof *seen);
    seen[lo] = h;
    seen_n++;
    seen_dirty = true;
}

static bool cur_line_seen(void) { return cur_say >= 0 && seen_has(script_str_hash(&S, S.code[S.says[cur_say] + 2])); }

static void seen_load(void)
{
    FILE *f = fopen(SEEN_PATH, "rb");
    if (!f) return;
    u32 hd[2];
    if (fread(hd, sizeof hd, 1, f) == 1 && hd[0] == SEEN_MAGIC && hd[1] < 1000000) {
        seen_cap = hd[1] > 4096 ? hd[1] : 4096;
        seen = malloc(seen_cap * sizeof *seen);
        if (seen && fread(seen, sizeof *seen, hd[1], f) == hd[1]) seen_n = hd[1];
    }
    fclose(f);
    for (int i = 1; i < seen_n; i++)  // must be sorted for the binary search
        if (seen[i] <= seen[i - 1]) { seen_n = 0; break; }
}

static void seen_save(void)
{
    if (!seen_dirty) return;
    FILE *f = fopen(SEEN_PATH ".tmp", "wb");
    if (!f) return;
    u32 hd[2] = {SEEN_MAGIC, (u32)seen_n};
    bool ok = fwrite(hd, sizeof hd, 1, f) == 1 && (seen_n == 0 || fwrite(seen, sizeof *seen, seen_n, f) == (size_t)seen_n);
    if (fclose(f) == 0 && ok) {
        remove(SEEN_PATH);
        rename(SEEN_PATH ".tmp", SEEN_PATH);
        seen_dirty = false;
    } else {
        remove(SEEN_PATH ".tmp");
    }
}

// ------------------------------------------------------------------ backlog
static void hist_push(int who, const char *text)
{
    if (!text[0]) return;
    if (hist_n == HIST_MAX) {
        free(hist[0].text);
        memmove(&hist[0], &hist[1], sizeof(hist[0]) * (HIST_MAX - 1));
        hist_n--;
    }
    hist[hist_n].who = who;
    hist[hist_n].text = strdup(text);
    if (hist[hist_n].text) hist_n++;
}

static void hist_clear(void)
{
    for (int i = 0; i < hist_n; i++) free(hist[i].text);
    hist_n = 0;
}

static void persist_apply(void)
{
    for (int i = 0; i < S.nvars; i++)
        if (var_persist[i]) vars[i] = persist_vals[i];
}

static void reset_runtime(void)
{
    audio_stop_all();
    audio_reset_volumes();
    hist_clear();
    auto_on = false;
    skip_mode = false;
    for (int i = 0; i < MAX_PLAYING; i++) playing[i].chan = -1;
    for (int i = 0; i < S.nvars; i++) vars[i] = S.vars[i * 2 + 1];
    persist_apply();
    csp = 0;
    scene_clear(&cur);
    commit_scene();
    scene_finish_transition();
    pending_trans = -2;
    nvl_clear();
    nvl_mode = false;
    window_on = true;
    time_of_day = 0;
    g_sprite_time = 0;
    map_reset_all(true);
    map_current = 0;
    save_title[0] = 0;
    notify_until = 0;
    cards_reset();
    movie_stop();
    credits_text = -1;
    skipping = false;
    wstate = W_NONE;
}

static bool load_game(int slot)
{
    char path[64];
    slot_path(slot, path, sizeof path);
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    static SaveHeader h;
    if (fread(&h, sizeof h, 1, f) != 1 || h.magic != SAVE_MAGIC || h.nvars < 0 || h.nvars > 100000) {
        fclose(f);
        return false;
    }
    bool exact = h.hash == S.hash;
    int new_pc = exact ? h.pc : resolve_anchor(&h.at);
    int new_csp = h.csp < 0 ? 0 : h.csp > 64 ? 64 : h.csp;
    int new_stack[64];
    for (int i = 0; i < new_csp; i++) {
        new_stack[i] = exact ? h.callstack[i] : resolve_anchor(&h.frames[i]);
        if (new_stack[i] < 0) { fclose(f); return false; }
    }
    if (new_pc < 0 || new_pc >= S.ncode) { fclose(f); return false; }

    reset_runtime();
    for (int i = 0; i < h.nvars; i++) {
        char name[NAME_LEN];
        int32_t val;
        if (fread(name, sizeof name, 1, f) != 1 || fread(&val, sizeof val, 1, f) != 1) break;
        name[NAME_LEN - 1] = 0;
        int v = exact && i < S.nvars && !strcmp(script_str(&S, S.vars[i * 2]), name) ? i : script_find_var(&S, name);
        if (v >= 0) vars[v] = val;
    }
    fclose(f);
    persist_apply();  // global flags win over the slot's copy

    pc = new_pc;
    csp = new_csp;
    memcpy(callstack, new_stack, sizeof(int) * new_csp);
    time_of_day = h.time_of_day;
    g_sprite_time = h.sprite_time;
    nvl_mode = h.nvl;
    window_on = h.window;
    map_current = h.map_current >= 0 && h.map_current < MAX_ZONES ? h.map_current : 0;

    u64 now = osGetTime();
    scene_clear(&cur);
    for (int i = 0; i < h.nshown && i < MAX_SHOWN; i++) {
        SaveShown *o = &h.shown[i];
        o->tag[sizeof o->tag - 1] = o->img[sizeof o->img - 1] = 0;
        int tag = script_find_str(&S, o->tag), img = script_find_image(&S, o->img);
        if (tag < 0 || img < 0) continue;
        Shown *it = &cur.items[cur.n++];
        *it = (Shown){.tag = tag, .img = img, .xpos = o->xpos, .xanchor = o->xanchor, .ypos = o->ypos,
                      .yanchor = o->yanchor, .zorder = o->zorder, .shown_at = now - o->shown_ms,
                      .zoom = o->zoom, .alpha = o->alpha, .atl = -1};
        if (exact && o->atl >= 0 && o->atl < S.natl) {  // ATL ids are only valid in the same build
            it->atl = o->atl;
            it->atl_start = now - o->atl_ms;
        }
    }
    commit_scene();
    for (int i = 0; i < S.nzones && i < MAX_ZONES; i++) {
        const char *key = script_str(&S, S.zones[i * 6]);
        for (int k = 0; k < MAX_ZONES; k++) {
            if (strcmp(h.zones[k].key, key)) continue;
            zone_label[i] = h.zones[k].label[0] ? script_label(&S, h.zones[k].label) : -1;
            zone_avail[i] = h.zones[k].avail;
            zone_been[i] = h.zones[k].been;
            zone_chibi[i] = -1;
            for (int c = 0; c < S.nchibi && h.zones[k].chibi[0]; c++)
                if (!strcmp(script_str(&S, S.chibi[c * 2]), h.zones[k].chibi)) zone_chibi[i] = c;
            break;
        }
    }
    snprintf(save_title, sizeof save_title, "%s", h.title);
    for (int i = 0; i < MAX_PLAYING; i++) {
        if (!h.playing[i].chan[0]) continue;
        int chan = script_find_str(&S, h.playing[i].chan), file = script_find_str(&S, h.playing[i].file);
        if (chan >= 0 && file >= 0) play_file(chan, file, 500, h.playing[i].loop);
    }
    if (!exact) {
        snprintf(notify_text, sizeof notify_text, "Сохранение из прошлой версии: продолжено с той же реплики");
        notify_until = osGetTime() + 3000;
        LOG("load: remapped pc %ld -> %d (label %s, line %ld)\n", (long)h.pc, pc, h.at.label, (long)h.at.ord);
    }
    wstate = W_NONE;
    ui = UI_GAME;
    return true;
}

static void scan_slots(void)
{
    for (int i = 0; i < NSLOTS; i++) {
        char path[64];
        slot_path(i, path, sizeof path);
        slot_info[i].used = false;
        FILE *f = fopen(path, "rb");
        if (!f) continue;
        static SaveHeader h;
        if (fread(&h, sizeof h, 1, f) == 1 && h.magic == SAVE_MAGIC) {
            slot_info[i].used = true;
            copy_utf8(slot_info[i].title, sizeof slot_info[i].title, h.title, NULL);
            snprintf(slot_info[i].text, sizeof slot_info[i].text, "%s", h.text);
            time_t t = (time_t)h.when;
            struct tm *tm = gmtime(&t);
            strftime(slot_info[i].date, sizeof slot_info[i].date, "%d.%m %H:%M", tm);
        }
        fclose(f);
    }
}

static void new_game(void)
{
    reset_runtime();
    pc = script_label(&S, "prologue");
    wstate = W_NONE;
    ui = UI_GAME;
}

// ------------------------------------------------------------------ ui widgets
// Look of the original game: notebook pages, the paper-on-twigs in-game menu, the dark
// dialogue box with leaf buttons; fonts calibri (text), corbel (headers), century gothic (title).
typedef struct { const char *label; const char *sub; } Button;
typedef struct { float x, y, w, h, gap; } ListGeom;

#define COL_INK C2D_Color32(0x4d, 0x2e, 0x19, 255)     // notebook text (settings_header)
#define COL_INK_SEL C2D_Color32(0xa2, 0x71, 0x46, 255)  // its hover colour
#define COL_GOLD C2D_Color32(0xff, 0xdd, 0x7d, 255)
#define COL_SHADOW C2D_Color32(0, 0, 0, 200)
#define COL_WHITE C2D_Color32(245, 245, 240, 255)
#define TXT_SCALE 0.55f
#define NAME_SCALE 0.6f
#define DLG_TEXT_X 12
#define DLG_TEXT_Y 25
#define DLG_TEXT_W 296

static ListGeom ui_geom(int n)
{
    switch (ui) {
    case UI_TITLE: return (ListGeom){30, 36 + (7 - n) * 14, 260, 26, 2};
    case UI_PAUSE: return (ListGeom){20, 37, 280, 22, 1};
    case UI_SAVE: case UI_LOAD: return (ListGeom){34, 40, 250, 17, 1};
    case UI_SETTINGS: return (ListGeom){34, 44, 250, 25, 2};
    default: {  // choice menu
        float h = n > 6 ? 22 : 28, gap = n > 6 ? 3 : 5;
        return (ListGeom){12, (BOT_H - n * (h + gap)) / 2, BOT_W - 24, h, gap};
    }
    }
}

// returns picked index (A / touch) or -1; handles d-pad
static int buttons_input(int n, int *sel, u32 kd, const touchPosition *tp)
{
    if (n <= 0) return -1;
    if (kd & KEY_DUP) *sel = (*sel + n - 1) % n;
    if (kd & KEY_DDOWN) *sel = (*sel + 1) % n;
    if (kd & KEY_A) return *sel;
    if (kd & KEY_TOUCH) {
        ListGeom g = ui_geom(n);
        for (int i = 0; i < n; i++) {
            float y = g.y + i * (g.h + g.gap);
            if (tp->px >= g.x - 10 && tp->px < g.x + g.w + 10 && tp->py >= y && tp->py < y + g.h + g.gap) return i;
        }
    }
    return -1;
}

// wrapped text in the main font (copy, so the caller's string is untouched); returns its height
static float draw_text_ex(GuiFont f, const char *s, float x, float y, float scale, u32 color, float wrap, u32 shadow)
{
    static char buf[4096];
    snprintf(buf, sizeof buf, "%s", s);
    int lines = wrap > 0 ? gui_wrap(f, buf, scale, wrap) : 1;
    gui_text(f, buf, x, y, 0.9f, scale, color, shadow, 0);
    return lines * gui_line_h(f, scale);
}

static void draw_text(const char *s, float x, float y, float scale, u32 color, float wrap)
{
    draw_text_ex(GF_MAIN, s, x, y, scale, color, wrap, COL_SHADOW);
}

static float text_h(const char *s, float scale, float width)
{
    static char buf[4096];
    snprintf(buf, sizeof buf, "%s", s);
    return gui_wrap(GF_MAIN, buf, scale, width) * gui_line_h(GF_MAIN, scale);
}

// the current scene's background, darkened, behind the bottom-screen UI
static void draw_bottom_backdrop(float dim)
{
    C2D_DrawRectSolid(0, 0, 0.1f, BOT_W, BOT_H, C2D_Color32(16, 20, 16, 255));
    for (int i = 0; i < shown.n; i++) {
        const Shown *it = &shown.items[i];
        if (it->img < 0 || it->img >= S.nimages) continue;
        const ImageDef *im = &S.images[it->img];
        if (im->kind != IMG_FILES || im->nlayers < 1 || (im->w > 0 && im->w < 1800)) continue;
        const C2D_Image *tex = scene_tex(im->layers[0].path);
        if (!tex || tex->subtex->width < 380) continue;  // a full-screen picture: background or CG
        C2D_ImageTint tint;
        u8 v = (u8)(255 * dim);
        C2D_PlainImageTint(&tint, C2D_Color32(v, v, v, 255), 1.0f);
        C2D_SetTintMode(C2D_TintMult);
        C2D_DrawImageAt(*tex, (BOT_W - tex->subtex->width) / 2.0f, 0, 0.12f, &tint, 1.0f, 1.0f);
        break;
    }
}

// dialogue toolbar: small icons (save, load, menu) left, leaves (history, skip, auto) right
enum { TB_NONE = -1, TB_SAVE, TB_LOAD, TB_MENU, TB_HISTORY, TB_SKIP, TB_AUTO, TB_N };
static const struct { float x, y, w, h; } tb_rect[TB_N] = {
    {6, 215, 32, 24}, {42, 215, 32, 24}, {78, 215, 32, 24}, {176, 206, 46, 33}, {224, 206, 46, 33}, {272, 206, 46, 33}};

static int toolbar_hit(const touchPosition *tp)
{
    for (int i = 0; i < TB_N; i++)
        if (tp->px >= tb_rect[i].x && tp->px < tb_rect[i].x + tb_rect[i].w && tp->py >= tb_rect[i].y &&
            tp->py < tb_rect[i].y + tb_rect[i].h)
            return i;
    return TB_NONE;
}

static void draw_toolbar(void)
{
    for (int i = 0; i < 3; i++) {  // icons sheet: 32x24 cells, idle/hover side by side
        int k = (i == 2 ? 2 : i) * 2;
        gui_image_part(GI_ICONS, (k % 2) * 34, (k / 2) * 26, 32, 24, tb_rect[i].x, tb_rect[i].y, 0.5f, 1.0f, 0.9f);
    }
    bool on[3] = {false, skip_mode || skipping, auto_on};
    for (int i = 0; i < 3; i++)  // leaves sheet: 46x33 cells; row = button, column = idle/active
        gui_image_part(GI_LEAVES, on[i] ? 48 : 0, i * 36, 46, 33, tb_rect[3 + i].x, tb_rect[3 + i].y, 0.5f, 1.0f, 1.0f);
}

static void draw_dialogue_frame(void)
{
    draw_bottom_backdrop(0.5f);
    gui_image((GuiImg)(GI_DLG_DAY + (g_sprite_time & 3)), 0, 0, 0.3f, 1.0f, 1.0f);
    if (!gui_has(GI_DLG_DAY)) C2D_DrawRectSolid(0, 0, 0.3f, BOT_W, 214, C2D_Color32(32, 38, 30, 225));
    draw_toolbar();
}

// list row highlight styles
static void draw_notebook_list(const Button *b, int n, int sel, float scale)
{
    ListGeom g = ui_geom(n);
    for (int i = 0; i < n; i++) {
        float y = g.y + i * (g.h + g.gap);
        if (i == sel) {
            C2D_DrawRectSolid(g.x - 4, y, 0.5f, g.w + 8, g.h, C2D_Color32(255, 236, 190, 110));
            gui_image_part(GI_MISC, 20, 20, 13, 17, g.x - 16, y + (g.h - 17) / 2, 0.6f, 1.0f, 1.0f);  // leaf
        }
        u32 c = i == sel ? COL_INK_SEL : COL_INK;
        float ty = y + (g.h - gui_line_h(GF_MAIN, scale)) / 2;
        gui_text(GF_MAIN, b[i].label, g.x, ty, 0.7f, scale, c, 0, 0);
        if (b[i].sub) gui_text(GF_MAIN, b[i].sub, g.x + 58, ty + 1, 0.7f, scale * 0.85f, c, 0, 0);
    }
}

static void draw_header(const char *s, u32 color, u32 shadow)
{
    gui_text(GF_HEAD, s, BOT_W / 2.0f, 12, 0.7f, 0.75f, color, shadow, C2D_AlignCenter);
}

// ------------------------------------------------------------------ input
static bool advance_pressed(u32 kd)
{
    return kd & (KEY_A | KEY_TOUCH | KEY_DDOWN);
}

static void finish_say(void)
{
    char vis[4096];
    copy_visible(say_raw, say_len, vis);
    if (nvl_mode) nvl_push(say_who, vis);
    hist_push(say_who, vis);
    if (cur_say >= 0) seen_add(script_str_hash(&S, S.code[S.says[cur_say] + 2]));
    wstate = W_NONE;
}

static const char *nothing_here[] = {"Тут ничего нет.", "Мне нечего тут делать.",
                                     "Пойду-ка я лучше ещё куда-нибудь."};

static int zone_at(float gx, float gy)
{
    for (int i = 0; i < S.nzones; i++) {
        const int32_t *z = &S.zones[i * 6];
        if (zone_avail[i] && gx >= z[2] && gx < z[4] && gy >= z[3] && gy < z[5]) return i;
    }
    return -1;
}

static void map_go(int z)
{
    zone_been[z]++;
    map_current = z;
    scene_clear(&cur);
    commit_scene();
    if (zone_label[z] >= 0) {
        pc = zone_label[z];
        wstate = W_NONE;
    } else {
        pc = map_show_pc;
        resume_pc = map_show_pc;
        start_say(0, nothing_here[osGetTime() % 3]);
    }
}

static void map_input(u32 kd, const touchPosition *tp)
{
    if (kd & (KEY_DLEFT | KEY_DUP | KEY_DRIGHT | KEY_DDOWN)) {
        int dir = (kd & (KEY_DLEFT | KEY_DUP)) ? -1 : 1;
        for (int k = 1; k <= S.nzones; k++) {
            int i = ((map_sel < 0 ? 0 : map_sel) + dir * k + S.nzones * 4) % S.nzones;
            if (zone_avail[i]) { map_sel = i; break; }
        }
    }
    if ((kd & KEY_A) && map_sel >= 0) { map_go(map_sel); return; }
    if (kd & KEY_TOUCH) {
        // bottom map is drawn at scale 1/6, y offset 10
        int z = zone_at(tp->px * 6.0f, (tp->py - 10) * 6.0f);
        if (z >= 0) {
            if (z == map_sel) map_go(z);
            else map_sel = z;
        }
    }
}

// how long auto mode keeps a finished segment on screen
static float auto_delay_ms(void)
{
    int chars = 0;
    for (int i = say_seg_start; i < say_seg_end && say_buf[i]; i = utf8_next(say_buf, i)) chars++;
    return (900.0f + 40.0f * chars) * auto_mult[cfg.auto_speed];
}

static void game_update(u32 kd, u32 kh, const touchPosition *tp, float dt)
{
    // hold R/B: skip; by default only lines already read (Ren'Py's default)
    bool held = (kh & (KEY_R | KEY_B)) != 0 || skip_mode;
    bool unread_stop = wstate == W_SAY && !cfg.skip_all && !at_fast && !cur_line_seen();
    if (unread_stop) skip_mode = false;  // like Ren'Py: skipping stops at unread text
    skipping = held && !unread_stop;
    if ((kd & KEY_Y) && wstate != W_CARDS) {
        auto_on = !auto_on;
        snprintf(notify_text, sizeof notify_text, auto_on ? "Авточтение включено (Y)" : "Авточтение выключено");
        notify_until = osGetTime() + 1500;
        auto_wait = 0;
    }
    switch (wstate) {
    case W_SAY: {
        float cps = cps_table[cfg.text_speed];
        if (say_shown < say_seg_end) {
            if (cps <= 0) {
                say_shown = say_seg_end;
            } else {
                say_acc += dt * cps;
                while (say_acc >= 1.0f && say_shown < say_seg_end) {
                    say_shown = utf8_next(say_buf, say_shown);
                    say_acc -= 1.0f;
                }
            }
        }
        bool adv = advance_pressed(kd) || skipping;
        if (!adv && auto_on && say_shown >= say_seg_end) {
            auto_wait += dt * 1000.0f;
            adv = auto_wait >= auto_delay_ms();
        }
        if (!adv) break;
        auto_wait = 0;
        if (say_shown < say_seg_end) {
            say_shown = say_seg_end;
        } else if (say_seg_end < say_len) {
            say_shown = say_seg_end + 1;  // skip marker
            say_seg_start = say_shown;
            seg_end_from(say_shown);
            if (skipping) say_shown = say_seg_end;
        } else {
            finish_say();
        }
        break;
    }
    case W_PAUSE: {
        bool adv = advance_pressed(kd) || skipping;
        if (auto_on && wait_until == U64_MAX) {  // "click to continue" pause
            auto_wait += dt * 1000.0f;
            adv = adv || auto_wait >= 1500.0f * auto_mult[cfg.auto_speed];
        }
        // hard pauses (credits, animated scenes) give way only to skipping
        if (osGetTime() >= wait_until || ((!wait_hard || at_fast) && adv) || (wait_hard && skipping)) {
            if (osGetTime() < wait_until && wait_hard) credits_text = -1;  // skipped credits roll
            wstate = W_NONE;
            auto_wait = 0;
        }
        break;
    }
    case W_TRANS:
        if (pending_trans < 0 && (!scene_transition_active() || advance_pressed(kd) || skipping)) {
            scene_finish_transition();
            wstate = W_NONE;
        }
        break;
    case W_CHAPTER:
        if (osGetTime() - chapter_start > 3000 || advance_pressed(kd) || skipping) wstate = W_NONE;
        break;
    case W_MENU: {
        int pick = buttons_input(menu_n, &menu_sel, kd, tp);
        if (pick >= 0) {
            pc = menu_items[pick].target;
            wstate = W_NONE;
            autosave();
        }
        break;
    }
    case W_MAP: map_input(kd, tp); break;
    case W_MOVIE:
        if (movie_update(kd)) wstate = W_NONE;
        break;
    case W_CARDS: {
        int32_t label = -1;
        int r = cards_update(kd, tp, &label);
        if (r != CARDS_CONTINUE) LOG("cards %s -> pc %ld\n", r == CARDS_CALL ? "call" : "jump", (long)label);
        if (r == CARDS_CALL) {  // interruption: run the label, then re-enter OP_CARDS
            if (csp < 64) callstack[csp++] = cards_pc;
            pc = label;
            wstate = W_NONE;
        } else if (r == CARDS_JUMP) {
            if (label >= 0) pc = label;
            else pc = cards_pc + 1;
            wstate = W_NONE;
        }
        break;
    }
    default: break;
    }
}

static void open_slots(UiMode mode, UiMode back)
{
    scan_slots();
    ui = mode;
    ui_back = back;
    ui_sel = mode == UI_SAVE ? 1 : 0;
}

static int title_buttons(Button *b, int *actions)
{
    int n = 0;
    if (slot_info[0].used) { b[n] = (Button){"Продолжить", NULL}; actions[n++] = 0; }
    b[n] = (Button){"Начать игру", NULL}; actions[n++] = 1;
    b[n] = (Button){"Загрузить", NULL}; actions[n++] = 2;
    b[n] = (Button){"Галерея", NULL}; actions[n++] = 6;
    // the game's bundled mod (original: Mods menu); it checks itself that every ending is unlocked
    if (script_label(&S, "zhenya_route") >= 0) { b[n] = (Button){"Моды", NULL}; actions[n++] = 5; }
    b[n] = (Button){"Настройки", NULL}; actions[n++] = 4;
    b[n] = (Button){"Выход", NULL}; actions[n++] = 3;
    return n;
}

static const Button pause_buttons[] = {{"Продолжить", NULL}, {"Сохранить", NULL},    {"Загрузить", NULL},
                                       {"История", NULL},    {"Настройки", NULL},    {"Главное меню", NULL},
                                       {"Выход", NULL}};
#define NPAUSE 7

// settings screen rows
#define NSET 6
static void settings_label(int i, char *label, size_t ln, char *value, size_t vn)
{
    static const char *labels[NSET] = {"Скорость текста", "Авточтение (Y)", "Музыка", "Звуки и эмбиент",
                                       "Перемотка R/B", "Назад"};
    snprintf(label, ln, "%s", labels[i]);
    value[0] = 0;
    switch (i) {
    case 0: snprintf(value, vn, "< %s >", speed_names[cfg.text_speed]); break;
    case 1: snprintf(value, vn, "< %s >", auto_names[cfg.auto_speed]); break;
    case 4: snprintf(value, vn, "< %s >", cfg.skip_all ? "весь текст" : "прочитанное"); break;
    }
}

static void settings_change(int i, int d)
{
    switch (i) {
    case 0: cfg.text_speed = clampi(cfg.text_speed + d, 0, 4); break;
    case 1: cfg.auto_speed = clampi(cfg.auto_speed + d, 0, 4); break;
    case 2: cfg.music = clampi(cfg.music + d, 0, 10); break;
    case 3: cfg.sound = clampi(cfg.sound + d, 0, 10); break;
    case 4: cfg.skip_all = !cfg.skip_all; break;
    }
    config_apply();
}

static bool quit_requested;

static bool cfg_at_max(int i)
{
    switch (i) {
    case 0: return cfg.text_speed == 4;
    case 1: return cfg.auto_speed == 4;
    case 2: return cfg.music == 10;
    case 3: return cfg.sound == 10;
    default: return false;
    }
}

static void ui_update(u32 kd, u32 kh, const touchPosition *tp, float dt)
{
    switch (ui) {
    case UI_GAME:
        if (kd & KEY_START) { ui = UI_PAUSE; ui_sel = 0; return; }
        if ((kd & KEY_TOUCH) && (wstate == W_SAY || wstate == W_PAUSE || wstate == W_TRANS || wstate == W_NONE)) {
            int hit = toolbar_hit(tp);
            if (hit != TB_NONE) {
                kd &= ~KEY_TOUCH;
                switch (hit) {
                case TB_SAVE: open_slots(UI_SAVE, UI_GAME); return;
                case TB_LOAD: open_slots(UI_LOAD, UI_GAME); return;
                case TB_MENU: ui = UI_PAUSE; ui_sel = 0; return;
                case TB_HISTORY:
                    if (hist_n > 0) { ui = UI_HISTORY; ui_back = UI_GAME; hist_scroll = 0; }
                    return;
                case TB_SKIP: skip_mode = !skip_mode; break;
                case TB_AUTO: auto_on = !auto_on; auto_wait = 0; break;
                }
            }
        }
        if (hist_n > 0 && wstate != W_CARDS && wstate != W_MOVIE &&
            ((kd & KEY_L) || ((kd & KEY_DUP) && wstate == W_SAY))) {
            ui = UI_HISTORY;
            ui_back = UI_GAME;
            hist_scroll = 0;
            return;
        }
        if (wstate == W_END && (kd & KEY_A)) { ui = UI_TITLE; ui_sel = 0; scan_slots(); return; }
        game_update(kd, kh, tp, dt);
        break;
    case UI_TITLE: {
        Button b[7];
        int act[7], n = title_buttons(b, act);
        int pick = buttons_input(n, &ui_sel, kd, tp);
        if (pick < 0) break;
        switch (act[pick]) {
        case 0: if (!load_game(0)) new_game(); break;
        case 1: new_game(); break;
        case 2: open_slots(UI_LOAD, UI_TITLE); break;
        case 3: quit_requested = true; break;
        case 4: ui = UI_SETTINGS; ui_back = UI_TITLE; ui_sel = 0; break;
        case 5: new_game(); pc = script_label(&S, "zhenya_route"); break;
        case 6: gallery_open(); ui = UI_GALLERY; break;
        }
        break;
    }
    case UI_PAUSE: {
        if (kd & (KEY_START | KEY_B)) { ui = UI_GAME; break; }
        int pick = buttons_input(NPAUSE, &ui_sel, kd, tp);
        switch (pick) {
        case 0: ui = UI_GAME; break;
        case 1: open_slots(UI_SAVE, UI_PAUSE); break;
        case 2: open_slots(UI_LOAD, UI_PAUSE); break;
        case 3: ui = UI_HISTORY; ui_back = UI_PAUSE; hist_scroll = 0; break;
        case 4: ui = UI_SETTINGS; ui_back = UI_PAUSE; ui_sel = 0; break;
        case 5: ui = UI_GAME; autosave(); audio_stop_all(); ui = UI_TITLE; ui_sel = 0; scan_slots(); break;
        case 6: ui = UI_GAME; autosave(); quit_requested = true; break;
        }
        break;
    }
    case UI_GALLERY:
        if (!gallery_update(kd, tp)) { ui = UI_TITLE; scan_slots(); }
        break;
    case UI_HISTORY:
        if (kd & (KEY_B | KEY_L | KEY_START | KEY_A)) { ui = ui_back; ui_sel = ui_back == UI_PAUSE ? 3 : 0; break; }
        if (kd & (KEY_DUP | KEY_CPAD_UP)) hist_scroll = clampi(hist_scroll + 1, 0, hist_n - 1);
        if (kd & (KEY_DDOWN | KEY_CPAD_DOWN)) {
            if (hist_scroll == 0 && ui_back == UI_GAME) { ui = UI_GAME; break; }  // scrolled past the newest
            hist_scroll = clampi(hist_scroll - 1, 0, hist_n - 1);
        }
        if (kd & KEY_DLEFT) hist_scroll = clampi(hist_scroll + 5, 0, hist_n - 1);
        if (kd & KEY_DRIGHT) hist_scroll = clampi(hist_scroll - 5, 0, hist_n - 1);
        if (kd & KEY_TOUCH) hist_scroll = clampi(hist_scroll + (tp->py < BOT_H / 2 ? 1 : -1), 0, hist_n - 1);
        break;
    case UI_SETTINGS: {
        if (kd & (KEY_B | KEY_START)) { config_save(); ui = ui_back; ui_sel = ui_back == UI_PAUSE ? 4 : 0; break; }
        if (kd & KEY_DLEFT) settings_change(ui_sel, -1);
        if (kd & KEY_DRIGHT) settings_change(ui_sel, +1);
        int prev = ui_sel, pick = buttons_input(NSET, &ui_sel, kd, tp);
        if (pick == NSET - 1) { config_save(); ui = ui_back; ui_sel = ui_back == UI_PAUSE ? 4 : 0; break; }
        (void)prev;
        if (pick >= 0 && (kd & KEY_TOUCH)) {  // touch: left half lowers, right half raises
            ui_sel = pick;
            settings_change(pick, tp->px < BOT_W / 2 ? -1 : 1);
        } else if (pick >= 0) {
            if (pick == 4) settings_change(pick, 1);
            else settings_change(pick, cfg_at_max(pick) ? -100 : 1);  // A: step up, wrap to the minimum
        }
        break;
    }
    case UI_SAVE:
    case UI_LOAD: {
        if (kd & KEY_B) { ui = ui_back; ui_sel = 0; break; }
        int pick = buttons_input(NSLOTS, &ui_sel, kd, tp);
        if (pick < 0) break;
        if (ui == UI_SAVE) {
            if (pick == 0) break;  // autosave slot is read-only
            ui = UI_GAME;
            if (save_game(pick)) {
                snprintf(notify_text, sizeof notify_text, "Сохранено в слот %d", pick);
                notify_until = osGetTime() + 2000;
            }
        } else if (slot_info[pick].used) {
            if (!load_game(pick)) {
                snprintf(notify_text, sizeof notify_text, "Не удалось загрузить сохранение");
                notify_until = osGetTime() + 3000;
            }
        }
        break;
    }
    }
}

// ------------------------------------------------------------------ drawing
static u32 who_color(int who)
{
    if (who < 0 || who >= S.nchars) return C2D_Color32(255, 255, 255, 255);
    u32 c = S.chars[who].color[time_of_day & 3];
    return C2D_Color32(c >> 24, (c >> 16) & 0xFF, (c >> 8) & 0xFF, 255);
}


static void draw_map(float x0, float y0, float k, bool chibis)
{
    scene_draw_tex(S.map_pics[0], 0, 0, 0, 0, x0, y0, k, 1.0f);
    for (int i = 0; i < S.nzones; i++) {
        if (!zone_avail[i]) continue;
        const int32_t *z = &S.zones[i * 6];
        int pic = i == map_sel ? S.map_pics[2] : S.map_pics[1];
        scene_draw_tex(pic, z[2], z[3], z[4], z[5], x0 + z[2] * k, y0 + z[3] * k, k, 1.0f);
        if (chibis && zone_chibi[i] >= 0 && zone_chibi[i] < S.nchibi && (osGetTime() / 500) % 2)
            scene_draw_tex(S.chibi[zone_chibi[i] * 2 + 1], 0, 0, 0, 0, x0 + z[2] * k, y0 + z[3] * k, k, 1.0f);
    }
}

static void draw_bottom(void)
{
    u32 white = COL_WHITE;
    switch (ui) {
    case UI_GALLERY:
        gallery_draw_bottom();
        return;
    case UI_TITLE: {
        Button b[7];
        int act[7], n = title_buttons(b, act);
        gui_image(GI_TITLE_BOTTOM, 0, 0, 0.1f, 1.0f, 1.0f);
        gui_text(GF_HEAD, "Бесконечное лето", BOT_W / 2.0f, 8, 0.7f, 0.85f, COL_GOLD, COL_SHADOW, C2D_AlignCenter);
        ListGeom g = ui_geom(n);
        for (int i = 0; i < n; i++) {
            float y = g.y + i * (g.h + g.gap);
            bool sel = i == ui_sel;
            if (sel) C2D_DrawRectSolid(g.x, y, 0.5f, g.w, g.h, C2D_Color32(0, 0, 0, 90));
            // settings_link style: century gothic, #909ca3, hover white
            gui_text(GF_MENU, b[i].label, BOT_W / 2.0f, y + 3, 0.7f, 0.62f,
                     sel ? C2D_Color32(255, 255, 255, 255) : C2D_Color32(0x90, 0x9c, 0xa3, 255), COL_SHADOW, C2D_AlignCenter);
            if (sel) {
                float w = gui_text_width(GF_MENU, b[i].label, 0.62f);
                gui_image_part(GI_MISC, 40, 20, 20, 19, BOT_W / 2.0f - w / 2 - 26, y + 4, 0.7f, 1.0f, 1.0f);  // star
                gui_image_part(GI_MISC, 40, 20, 20, 19, BOT_W / 2.0f + w / 2 + 6, y + 4, 0.7f, 1.0f, 1.0f);
            }
        }
        return;
    }
    case UI_PAUSE: {
        draw_bottom_backdrop(0.35f);
        gui_image(GI_PAPER, 10, 14, 0.3f, 1.0f, 1.0f);
        ListGeom g = ui_geom(NPAUSE);
        for (int i = 0; i < NPAUSE; i++) {
            float y = g.y + i * (g.h + g.gap);
            bool sel = i == ui_sel;
            if (sel) gui_image(GI_MENUBAR, 10, y - 2, 0.5f, 1.0f, 1.0f);
            gui_text(GF_MAIN, pause_buttons[i].label, BOT_W / 2.0f, y + 2, 0.7f, 0.6f,
                     sel ? C2D_Color32(0xa6, 0xe3, 0x5a, 255) : C2D_Color32(0x6b, 0x4a, 0x2e, 255), 0, C2D_AlignCenter);
        }
        return;
    }
    case UI_SETTINGS: {
        gui_image(GI_NB_PREFS, 0, 0, 0.1f, 1.0f, 1.0f);
        draw_header("Настройки", COL_INK, 0);
        ListGeom g = ui_geom(NSET);
        for (int i = 0; i < NSET; i++) {
            float y = g.y + i * (g.h + g.gap);
            bool sel = i == ui_sel;
            if (sel) {
                C2D_DrawRectSolid(g.x - 4, y, 0.5f, g.w + 8, g.h, C2D_Color32(255, 236, 190, 110));
                gui_image_part(GI_MISC, 20, 20, 13, 17, g.x - 16, y + 5, 0.6f, 1.0f, 1.0f);
            }
            u32 c = sel ? COL_INK_SEL : COL_INK;
            char label[64], value[48];
            settings_label(i, label, sizeof label, value, sizeof value);
            float ty = y + (g.h - gui_line_h(GF_MAIN, 0.5f)) / 2;
            gui_text(GF_MAIN, label, g.x, ty, 0.7f, 0.5f, c, 0, 0);
            if (i == 2 || i == 3) {  // volume: the game's slider bar
                int v = i == 2 ? cfg.music : cfg.sound;
                float bx = g.x + 128, by = y + g.h / 2 - 4;
                gui_image_part(GI_MISC, 0, 0, 110, 9, bx, by, 0.6f, 1.0f, 1.0f);
                if (v > 0) gui_image_part(GI_MISC, 0, 10, 110 * v / 10.0f, 9, bx, by, 0.61f, 1.0f, 1.0f);
                gui_image_part(GI_MISC, 0, 20, 16, 16, bx + 110 * v / 10.0f - 8, by - 4, 0.62f, 1.0f, 1.0f);
            } else if (value[0]) {
                gui_text(GF_MAIN, value, g.x + g.w, ty, 0.7f, 0.5f, c, 0, C2D_AlignRight);
            }
        }
        gui_text(GF_MAIN, "влево/вправо — менять, B — назад", BOT_W / 2.0f, 209, 0.7f, 0.38f,
                 C2D_Color32(0x7a, 0x5a, 0x40, 255), 0, C2D_AlignCenter);
        return;
    }
    case UI_HISTORY: {
        gui_image(GI_NB_HISTORY, 0, 0, 0.1f, 1.0f, 1.0f);
        draw_header("История", COL_INK, 0);
        // newest at the bottom; hist_scroll entries hidden below
        float y = 204, x = 38, w = 246;
        for (int i = hist_n - 1 - hist_scroll; i >= 0 && y > 44; i--) {
            float th = text_h(hist[i].text, 0.48f, w);
            bool named = hist[i].who >= 0 && hist[i].who < S.nchars && S.chars[hist[i].who].name >= 0;
            float nh = named ? gui_line_h(GF_MAIN, 0.48f) : 0;
            y -= th + nh + 5;
            if (y < 36) break;
            if (named) {
                u32 c = who_color(hist[i].who);  // character colours are made for a dark box: darken them
                u32 d = C2D_Color32(((c >> 0) & 0xFF) * 6 / 10, ((c >> 8) & 0xFF) * 6 / 10, ((c >> 16) & 0xFF) * 6 / 10, 255);
                gui_text(GF_MAIN, script_str(&S, S.chars[hist[i].who].name), x, y, 0.7f, 0.48f, d, 0, 0);
            }
            u32 col = i == hist_n - 1 - hist_scroll ? COL_INK : C2D_Color32(0x6a, 0x50, 0x3c, 255);
            draw_text_ex(GF_MAIN, hist[i].text, x, y + nh, 0.48f, col, w, 0);
        }
        char hint[96];
        snprintf(hint, sizeof hint, "%d/%d · вверх/вниз — листать, B — назад", hist_n - hist_scroll, hist_n);
        gui_text(GF_MAIN, hint, BOT_W / 2.0f, 207, 0.7f, 0.38f, C2D_Color32(0x7a, 0x5a, 0x40, 255), 0,
                 C2D_AlignCenter);
        return;
    }
    case UI_SAVE:
    case UI_LOAD: {
        Button b[NSLOTS];
        static char labels[NSLOTS][48], subs[NSLOTS][128];
        for (int i = 0; i < NSLOTS; i++) {
            if (i == 0) snprintf(labels[i], sizeof labels[i], "Авто");
            else snprintf(labels[i], sizeof labels[i], "Слот %d", i);
            if (slot_info[i].used)
                snprintf(subs[i], sizeof subs[i], "%s · %s", slot_info[i].date, slot_info[i].title);
            else
                snprintf(subs[i], sizeof subs[i], "— пусто —");
            b[i] = (Button){labels[i], subs[i]};
        }
        gui_image(ui == UI_SAVE ? GI_NB_SAVE : GI_NB_LOAD, 0, 0, 0.1f, 1.0f, 1.0f);
        draw_header(ui == UI_SAVE ? "Сохранить" : "Загрузить", COL_INK, 0);
        draw_notebook_list(b, NSLOTS, ui_sel, 0.46f);
        gui_text(GF_MAIN, ui == UI_SAVE ? "A — сохранить, B — назад" : "A — загрузить, B — назад", BOT_W / 2.0f, 207,
                 0.7f, 0.38f, C2D_Color32(0x7a, 0x5a, 0x40, 255), 0, C2D_AlignCenter);
        return;
    }
    case UI_GAME: break;
    }

    if (wstate == W_CARDS) {
        cards_draw_bottom();
        return;
    }
    if (wstate == W_MOVIE) {
        C2D_DrawRectSolid(0, 0, 0.1f, BOT_W, BOT_H, C2D_Color32(0, 0, 0, 255));
        gui_text(GF_MAIN, "A / B / касание — пропустить ролик", BOT_W / 2.0f, 112, 0.7f, 0.45f,
                 C2D_Color32(150, 150, 150, 255), 0, C2D_AlignCenter);
        return;
    }
    if (wstate == W_MAP) {
        draw_map(0, 10, 1.0f / 6.0f, true);
        C2D_DrawRectSolid(0, 190, 0.6f, BOT_W, 50, C2D_Color32(20, 26, 18, 210));
        if (map_sel >= 0) draw_text(script_str(&S, S.zones[map_sel * 6 + 1]), 10, 194, 0.6f, COL_GOLD, 300);
        draw_text("Коснись зоны дважды или выбери крестовиной и нажми A", 10, 220, 0.38f,
                  C2D_Color32(190, 190, 190, 255), 300);
        return;
    }
    if (wstate == W_MENU) {
        draw_bottom_backdrop(0.45f);
        ListGeom g = ui_geom(menu_n);
        if (menu_caption) draw_text(menu_caption, 8, 4, 0.45f, COL_GOLD, 300);
        for (int i = 0; i < menu_n; i++) {
            float y = g.y + i * (g.h + g.gap);
            bool sel = i == menu_sel;
            // the game's choice box: dark, soft green edge
            C2D_DrawRectSolid(g.x, y, 0.5f, g.w, g.h, C2D_Color32(28, 34, 26, 225));
            u32 edge = sel ? C2D_Color32(0x9d, 0xcd, 0x55, 255) : C2D_Color32(0x55, 0x6b, 0x3a, 255);
            C2D_DrawRectSolid(g.x, y, 0.51f, g.w, 1, edge);
            C2D_DrawRectSolid(g.x, y + g.h - 1, 0.51f, g.w, 1, edge);
            const char *t = script_str(&S, menu_items[i].text);
            float sc = 0.52f;
            while (sc > 0.36f && gui_text_width(GF_MAIN, t, sc) > g.w - 12) sc -= 0.02f;
            gui_text(GF_MAIN, t, BOT_W / 2.0f, y + (g.h - gui_line_h(GF_MAIN, sc)) / 2, 0.7f, sc,
                     sel ? COL_GOLD : white, COL_SHADOW, C2D_AlignCenter);
        }
        return;
    }
    draw_dialogue_frame();
    if (wstate == W_END) {
        gui_text(GF_MAIN, "Конец этой ветки.\nA — в главное меню", BOT_W / 2.0f, 80, 0.7f, 0.6f, white, COL_SHADOW,
                 C2D_AlignCenter);
        return;
    }
    if (auto_on || skipping || skip_mode)
        gui_text(GF_MAIN, skipping || skip_mode ? "перемотка" : "авто", 116, 220, 0.8f, 0.42f, COL_GOLD, COL_SHADOW, 0);
    if (!window_on) return;

    char vis[4096];
    if (nvl_mode) {
        float y = 210;
        if (wstate == W_SAY) {
            copy_visible(say_buf, say_len, vis);
            y -= text_h(vis, TXT_SCALE, DLG_TEXT_W) + 3;
            copy_visible(say_buf, say_shown, vis);
            gui_text(GF_MAIN, vis, DLG_TEXT_X, y, 0.8f, TXT_SCALE, white, COL_SHADOW, 0);
        }
        for (int i = nvl_n - 1; i >= 0 && y > 14; i--) {
            float h = text_h(nvl_lines[i].text, TXT_SCALE, DLG_TEXT_W) + 3;
            if (y - h < 10) break;
            y -= h;
            draw_text_ex(GF_MAIN, nvl_lines[i].text, DLG_TEXT_X, y, TXT_SCALE, C2D_Color32(185, 185, 180, 255),
                         DLG_TEXT_W, COL_SHADOW);
        }
        return;
    }
    if (wstate != W_SAY) return;
    if (say_who >= 0 && say_who < S.nchars && S.chars[say_who].name >= 0)
        gui_text(GF_MAIN, script_str(&S, S.chars[say_who].name), 14, 3, 0.8f, NAME_SCALE, who_color(say_who),
                 COL_SHADOW, 0);
    copy_visible(say_buf, say_shown, vis);  // say_buf is already word-wrapped
    u32 col = (say_who >= 0 && S.chars[say_who].kind == CHAR_THOUGHT) ? C2D_Color32(200, 220, 255, 255) : white;
    gui_text(GF_MAIN, vis, DLG_TEXT_X, DLG_TEXT_Y, 0.8f, TXT_SCALE, col, COL_SHADOW, 0);
    if (say_shown >= say_seg_end && (osGetTime() / 400) % 2)
        C2D_DrawTriangle(BOT_W - 24, 196, COL_GOLD, BOT_W - 12, 196, COL_GOLD, BOT_W - 18, 203, COL_GOLD, 0.9f);
}

// top screen extras for one eye
static void draw_notify(float eye, float slider)
{
    if (osGetTime() >= notify_until) return;
    C2D_DrawRectSolid(0, 0, 0.9f, 400, 22, C2D_Color32(0, 0, 0, 170));
    C2D_Text t;
    C2D_TextFontParse(&t, font, tbuf, notify_text);
    C2D_DrawText(&t, C2D_WithColor, 8 - eye * slider * 1.5f, 3, 0.95f, 0.45f, 0.45f, C2D_Color32(255, 230, 160, 255));
}

static void draw_top_overlay(float eye, float slider)
{
    if (ui == UI_GALLERY) {
        gallery_draw_top(eye, slider);
        return;
    }
    if (ui == UI_TITLE) {
        float bx = scene_x0() + eye * slider * 4.0f;
        scene_draw_tex(S.title_bg, 0, 0, 0, 0, bx, 0, 240.0f / 1080.0f, 1.0f);
        // the original lights up the part of the board under the mouse: here, the selected item
        Button b[7];
        int act[7], n = title_buttons(b, act);
        static const int hot_of_action[7] = {0, 0, 1, 4, 3, -1, 2};  // continue/new, load, exit, tools, mods, gallery
        if (ui_sel >= 0 && ui_sel < n && hot_of_action[act[ui_sel]] >= 0) {
            int h = hot_of_action[act[ui_sel]];
            float hx, hy;
            gui_hot_pos(h, &hx, &hy);
            float pulse = 0.75f + 0.25f * sinf(osGetTime() / 300.0f);
            gui_image((GuiImg)(GI_HOT0 + h), bx + hx, hy, 0.55f, 1.0f, pulse);
            float hw, hh;  // + a soft golden frame: the hover alone is subtle at this size
            gui_image_size((GuiImg)(GI_HOT0 + h), &hw, &hh);
            u32 gc = C2D_Color32(0xff, 0xdd, 0x7d, (u8)(200 * pulse));
            float x1 = bx + hx - 2, y1 = hy - 2, x2 = bx + hx + hw + 2, y2 = hy + hh + 2;
            C2D_DrawRectSolid(x1, y1, 0.56f, x2 - x1, 2, gc);
            C2D_DrawRectSolid(x1, y2 - 2, 0.56f, x2 - x1, 2, gc);
            C2D_DrawRectSolid(x1, y1, 0.56f, 2, y2 - y1, gc);
            C2D_DrawRectSolid(x2 - 2, y1, 0.56f, 2, y2 - y1, gc);
        }
        draw_notify(eye, slider);
        return;
    }
    if (wstate == W_MOVIE) {
        C2D_DrawRectSolid(0, 0, 0.45f, 400, 240, C2D_Color32(0, 0, 0, 255));
        movie_draw();
        return;
    }
    if (ui != UI_TITLE && wstate == W_MAP)
        draw_map(scene_x0() + eye * slider * 3.0f, 0, 240.0f / 1080.0f, true);
    if (wstate == W_CHAPTER) {
        C2D_DrawRectSolid(0, 0, 0.8f, 400, 240, C2D_Color32(0, 0, 0, 255));
        u64 dt = osGetTime() - chapter_start;
        float a = dt < 500 ? dt / 500.0f : dt > 2500 ? (3000.0f - dt) / 500.0f : 1.0f;
        if (a < 0) a = 0;
        u8 al = (u8)(255 * a);
        char day[64] = "", title[128];
        const char *nl = strchr(chapter_title, '\n');
        if (nl) {
            snprintf(day, sizeof day, "%.*s", (int)(nl - chapter_title), chapter_title);
            snprintf(title, sizeof title, "%s", nl + 1);
            if (!strncmp(title, "День", strlen("День"))) day[0] = 0;  // «День первый» already says it
        } else {
            snprintf(title, sizeof title, "%s", chapter_title);
        }
        // floats slightly in front of the screen
        float cx = 200 - eye * slider * 2.0f, ts = 0.95f;
        while (ts > 0.5f && gui_text_width(GF_HEAD, title, ts) > 380) ts -= 0.05f;
        float th = gui_line_h(GF_HEAD, ts);
        float ty = 120 - th / 2 + (day[0] ? 12 : 0);
        if (day[0])
            gui_text(GF_HEAD, day, cx, ty - gui_line_h(GF_HEAD, 0.7f) - 4, 0.9f, 0.7f, C2D_Color32(0xff, 0xdd, 0x7d, al),
                     C2D_Color32(0, 0, 0, al), C2D_AlignCenter);
        static const float ox[4] = {-1, 1, 0, 0}, oy[4] = {0, 0, -1, 1};
        for (int k = 0; k < 4; k++)  // style.chapter: white with a 1px #ffdd7d outline
            gui_text(GF_HEAD, title, cx + ox[k], ty + oy[k], 0.9f, ts, C2D_Color32(0xff, 0xdd, 0x7d, al), 0, C2D_AlignCenter);
        gui_text(GF_HEAD, title, cx, ty, 0.91f, ts, C2D_Color32(255, 255, 255, al), 0, C2D_AlignCenter);
    }
    if (credits_text >= 0) {
        u64 dt = osGetTime() - credits_start;
        if (dt >= (u64)credits_ms) {
            credits_text = -1;
        } else {
            float k = credits_ms > 0 ? (float)dt / credits_ms : 1.0f;
            float y = (credits_y0 + (credits_y1 - credits_y0) * k) / 1000.0f * 240.0f;
            C2D_Text t;
            C2D_TextFontParse(&t, gui_font(GF_HEAD), tbuf, script_str(&S, credits_text));
            C2D_TextOptimize(&t);
            // in front of the slideshow: small negative parallax
            float x = 200 - eye * slider * 2.0f;
            C2D_DrawText(&t, C2D_WithColor | C2D_AlignCenter | C2D_WordWrap, x + 1, y + 1, 0.8f, 0.5f, 0.5f, C2D_Color32(0, 0, 0, 200), 380.0f);
            C2D_DrawText(&t, C2D_WithColor | C2D_AlignCenter | C2D_WordWrap, x, y, 0.81f, 0.5f, 0.5f, C2D_Color32(255, 255, 255, 255), 380.0f);
        }
    }
    if (ui == UI_PAUSE || ui == UI_SAVE || ui == UI_LOAD || ui == UI_HISTORY || ui == UI_SETTINGS)
        C2D_DrawRectSolid(0, 0, 0.85f, 400, 240, C2D_Color32(0, 0, 0, 110));
    draw_notify(eye, slider);
}

// ------------------------------------------------------------------ autotest (debug)
// sdmc:/es3ds/autotest.txt: "<interval_ms> <shots> [slider] [skip_lines] [fast] [seed]"
// fast=1: hold R (skip mode) the whole run, pick menu items / map zones at random (seeded)
static int at_interval, at_max, at_count, at_skip, at_seed, at_shoot_events;
static float at_slider = -1;
static u64 at_next;

static void dump_fb(gfxScreen_t scr, gfx3dSide_t side, int w, const char *name)
{
    u16 fw, fh;
    u8 *fb = gfxGetFramebuffer(scr, side, &fw, &fh);
    char path[128];
    snprintf(path, sizeof path, DATA_ROOT "/shots/%03d_%s.ppm", at_count, name);
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fprintf(f, "P6 %d 240 255\n", w);
    static u8 row[400 * 3];
    for (int y = 0; y < 240; y++) {
        for (int x = 0; x < w; x++) {
            const u8 *px = fb + ((x * 240) + (239 - y)) * 3;
            row[x * 3] = px[2];
            row[x * 3 + 1] = px[1];
            row[x * 3 + 2] = px[0];
        }
        fwrite(row, 1, w * 3, f);
    }
    fclose(f);
}

// sdmc:/es3ds/keys.txt (debug): lines "<ms since start> <KEY>" injected as key presses
#define MAX_KEYS 64
static struct { u32 t, key; } keyscript[MAX_KEYS];
static int keyscript_n, keyscript_i;
static u64 keyscript_t0;

static void keyscript_load(void)
{
    FILE *f = fopen(DATA_ROOT "/keys.txt", "r");
    if (!f) return;
    static const struct { const char *n; u32 k; } names[] = {
        {"A", KEY_A}, {"B", KEY_B}, {"X", KEY_X}, {"Y", KEY_Y}, {"L", KEY_L}, {"R", KEY_R},
        {"START", KEY_START}, {"UP", KEY_DUP}, {"DOWN", KEY_DDOWN}, {"LEFT", KEY_DLEFT}, {"RIGHT", KEY_DRIGHT}};
    unsigned t;
    char name[16];
    while (keyscript_n < MAX_KEYS && fscanf(f, "%u %15s", &t, name) == 2)
        for (size_t i = 0; i < sizeof names / sizeof names[0]; i++)
            if (!strcmp(names[i].n, name)) {
                keyscript[keyscript_n].t = t;
                keyscript[keyscript_n++].key = names[i].k;
            }
    fclose(f);
    keyscript_t0 = osGetTime();
}

static u32 keyscript_step(void)
{
    u32 k = 0;
    while (keyscript_i < keyscript_n && osGetTime() - keyscript_t0 >= keyscript[keyscript_i].t)
        k |= keyscript[keyscript_i++].key;
    return k;
}

static u32 autotest_step(void)
{
    if (!at_interval || at_count >= at_max) return 0;
    if (at_fast && ui == UI_GAME) {
        static int last_pc = -1, last_label = -2;
        static u64 since;
        u64 now = osGetTime();
        int li = script_label_at(&S, pc);
        if (li != last_label) {
            LOG("label %s\n", li >= 0 ? script_str(&S, S.labels[li * 2]) : "?");
            last_label = li;
        }
        if (pc != last_pc || wstate == W_CARDS || wstate == W_MOVIE) { last_pc = pc; since = now; }
        else if (now - since > 15000) { LOG("STUCK pc=%d wstate=%d\n", pc, wstate); since = now; }
        if (wstate == W_MENU && menu_n > 0) menu_sel = rand() % menu_n;
        if (wstate == W_MAP) {
            int n = 0, avail[MAX_ZONES];
            for (int i = 0; i < S.nzones; i++) if (zone_avail[i]) avail[n++] = i;
            if (n) map_sel = avail[rand() % n];
        }
        if (wstate == W_END) {
            LOG("END reached\n");
            at_count = at_max;
            return 0;
        }
        static int af, last_ws = -1;
        if (wstate != last_ws) {  // shoot every choice menu / map / chapter card as it appears
            if ((wstate == W_MENU || wstate == W_MAP || wstate == W_CHAPTER) && at_shoot_events) at_next = osGetTime() + 300;
            last_ws = wstate;
            af = 0;
        }
        if ((wstate == W_MENU || wstate == W_MAP || wstate == W_MOVIE || wstate == W_PAUSE) && ++af % 30 == 0)
            return KEY_A;
    }
    if (wstate == W_CARDS && cards_state() != CS_RESULTS) {  // play the card game: alternate "give away" (X) and pick (A)
        static int cf;
        if (++cf % 20 == 0) return (cf / 20) % 2 ? KEY_X : KEY_A;
    }
    if (at_skip > 0) {
        static bool flip;
        flip = !flip;
        if (flip && wstate == W_SAY) at_skip--;
        return flip ? KEY_A : 0;
    }
    u64 now = osGetTime();
    if (now < at_next) return 0;
    at_next = now + at_interval;
    // GPU transfers into the framebuffers are asynchronous: wait for them, so both eyes are the same frame
    C3D_FrameSync();
    gspWaitForVBlank();
    dump_fb(GFX_TOP, GFX_LEFT, 400, "L");
    if (at_slider > 0) dump_fb(GFX_TOP, GFX_RIGHT, 400, "R");
    dump_fb(GFX_BOTTOM, GFX_LEFT, 320, "B");
    LOG("shot %d pc=%d wstate=%d ui=%d\n", at_count, pc, wstate, ui);
    at_count++;
    if (at_count >= at_max && ui == UI_GAME) autosave();  // lets tests check save/load
    return keyscript_n ? 0 : KEY_A;  // with a key script the script does all the pressing
}

// ------------------------------------------------------------------ main
static void fatal_screen(const char *msg)
{
    consoleInit(GFX_BOTTOM, NULL);
    printf("%s\n\nSTART - exit\n", msg);
    while (aptMainLoop()) {
        hidScanInput();
        if (hidKeysDown() & KEY_START) break;
        gspWaitForVBlank();
    }
}

int main(void)
{
    osSetSpeedupEnable(true);  // New 3DS: 804 MHz + L2 cache; no-op on Old 3DS
    gfxInitDefault();
    gfxSet3D(true);
    g_log = fopen(DATA_ROOT "/log.txt", "w");

    // the data on the SD card is made by the PC installer from the player's own copy of the game
    int data_ver = 0;
    FILE *vf = fopen(DATA_ROOT "/data_version.txt", "r");
    if (vf) {
        if (fscanf(vf, "%d", &data_ver) != 1) data_ver = 0;
        fclose(vf);
    }
    if (data_ver != DATA_VERSION || !script_load(&S, DATA_ROOT "/script.bin")) {
        // the debug console font has no Cyrillic
        fatal_screen(data_ver && data_ver != DATA_VERSION
                     ? "Game data on the SD card is from\nanother version of the port.\n\n"
                       "Run the installer from the same release\nas es3ds.3dsx again."
                     : "Game data not found: sdmc:/es3ds\n\n"
                       "Run the ES3DS installer on a PC:\nit converts your Everlasting Summer\n"
                       "(free on Steam) and copies it\nto the SD card.");
        gfxExit();
        return 0;
    }
    vars = calloc(S.nvars + 1, sizeof(int32_t));
    for (int i = 0; i < MAX_PLAYING; i++) playing[i].chan = -1;
    persist_init();
    srand(osGetTime());

    C3D_Init(C3D_DEFAULT_CMDBUF_SIZE);
    C2D_Init(8192);  // credits in 3D: ~700 glyphs x shadow x 2 eyes, plus scene and snow
    C2D_Prepare();
    C3D_RenderTarget *left = C2D_CreateScreenTarget(GFX_TOP, GFX_LEFT);
    C3D_RenderTarget *right = C2D_CreateScreenTarget(GFX_TOP, GFX_RIGHT);
    C3D_RenderTarget *bot = C2D_CreateScreenTarget(GFX_BOTTOM, GFX_LEFT);
    tbuf = C2D_TextBufNew(8192);
    gui_init(tbuf);
    font = gui_font(GF_MAIN);
    scene_init(&S, DATA_ROOT);
    cards_init(&S, vars, font, tbuf);
    scene_set_underlay(cards_draw_underlay);
    scene_set_font(font, tbuf);
    bool sound_ok = audio_init();
    config_load();
    seen_load();
    gallery_init(&S);
    reset_runtime();
    scan_slots();

    // debug: sdmc:/es3ds/start.txt jumps straight to a label
    FILE *sf = fopen(DATA_ROOT "/start.txt", "r");
    if (sf) {
        char start[64] = "";
        if (fgets(start, sizeof start, sf)) start[strcspn(start, "\r\n ")] = 0;
        fclose(sf);
        if (!strcmp(start, "!load")) {  // resume the autosave (tests save/load)
            LOG("load auto: %s\n", load_game(0) ? "ok" : "FAILED");
        } else {
            int p = start[0] == '@' ? atoi(start + 1) : script_label(&S, start);  // "@pc" for debugging
            if (p >= 0) { new_game(); pc = p; }
        }
    }
    if (!sound_ok) {  // ndsp needs sdmc:/3ds/dspfirm.cdc (dumped once with the DSP1 homebrew)
        snprintf(notify_text, sizeof notify_text, "Нет звука: запусти DSP1 один раз (создаст 3ds/dspfirm.cdc)");
        notify_until = osGetTime() + 8000;
    }
    LOG("script hash %08lx strings=%d images=%d code=%d zones=%d\n", S.hash, S.nstr, S.nimages, S.ncode, S.nzones);

    FILE *af = fopen(DATA_ROOT "/autotest.txt", "r");
    if (af) {
        if (fscanf(af, "%d %d %f %d %d %d", &at_interval, &at_max, &at_slider, &at_skip, &at_fast, &at_seed) < 2)
            at_interval = 0;
        if (at_seed) srand(at_seed);
        at_shoot_events = at_interval >= 100000;  // huge interval: shots only at those events
        fclose(af);
        mkdir(DATA_ROOT "/shots", 0777);
        at_next = osGetTime() + 2000;
    }

    keyscript_load();
    u64 last = osGetTime(), next_stats = last + 10000;
    while (aptMainLoop() && !quit_requested) {
        if (g_log && osGetTime() >= next_stats) {
            char st[512];
            audio_stats(st, sizeof st);
            LOG("tex: prefetched=%lu on_demand=%lu load_total=%lums max=%lums\n",
                (unsigned long)g_texstats.prefetched, (unsigned long)g_texstats.on_demand,
                (unsigned long)g_texstats.total_ms, (unsigned long)g_texstats.max_ms);
            LOG("%s\n", st);
            next_stats = osGetTime() + (at_interval ? 3000 : 30000);  // tests: often; console: spare the SD
        }
        hidScanInput();
        u32 kd = hidKeysDown(), kh = hidKeysHeld();
        kd |= autotest_step() | keyscript_step();
        if (at_fast && at_count < at_max) kh |= KEY_R;
        touchPosition tp;
        hidTouchRead(&tp);
        u64 now = osGetTime();
        float dt = (now - last) / 1000.0f;
        last = now;

        ui_update(kd, kh, &tp, dt);
        if (ui == UI_GAME && wstate == W_NONE) vm_run();
        prefetch_tick();

        float slider = at_slider >= 0 ? at_slider : osGet3DSliderState();
        scene_cache_tick();
        C3D_FrameBegin(C3D_FRAME_SYNCDRAW);
        movie_gc();
        gallery_gc();
        C2D_TextBufClear(tbuf);
        if (pending_trans >= 0) {
            scene_begin_transition(&shown, pending_trans);
            pending_trans = -2;
            commit_scene();
        }
        for (int e = 0; e < (slider > 0 ? 2 : 1); e++) {
            C3D_RenderTarget *t = e ? right : left;
            float eye = slider > 0 ? (e ? 1.0f : -1.0f) : 0.0f;
            C2D_TargetClear(t, C2D_Color32(0, 0, 0, 255));
            if (ui == UI_TITLE || ui == UI_GALLERY) C2D_SceneBegin(t);
            else scene_draw_eye(t, &shown, eye, slider);
            draw_top_overlay(eye, slider);
        }
        C2D_TargetClear(bot, C2D_Color32(18, 18, 24, 255));
        C2D_SceneBegin(bot);
        draw_bottom();
        C3D_FrameEnd(0);
    }

    bool in_game = ui == UI_GAME || ui == UI_PAUSE || ui == UI_HISTORY ||
                   ((ui == UI_SAVE || ui == UI_LOAD || ui == UI_SETTINGS) && ui_back != UI_TITLE);
    if (in_game) { ui = UI_GAME; autosave(); }
    seen_save();
    gallery_save();
    audio_exit();
    scene_exit();
    C2D_TextBufDelete(tbuf);
    gui_exit();
    C2D_Fini();
    C3D_Fini();
    if (g_log) fclose(g_log);
    gfxExit();
    return 0;
}
