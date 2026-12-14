// Day 2 card minigame — native port of card_game_engine.rpy + rivals.rpy
#pragma once
#include <3ds.h>
#include <citro2d.h>
#include "script.h"

// keep in sync with CARD_STATES in tools/compile.py
enum {
    CS_INIT, CS_RIVAL_SELECT, CS_ME_DEFEND_1, CS_ME_DEFEND_2, CS_RIVAL_GET, CS_ME_SELECT_1,
    CS_ME_SELECT_2, CS_RIVAL_DEFEND, CS_ME_GET, CS_RESULTS, CS_WIN, CS_DRAW, CS_FAIL,
};
enum { CARDS_CONTINUE, CARDS_CALL, CARDS_JUMP };

void cards_init(const Script *s, int32_t *vars, C2D_Font font, C2D_TextBuf tbuf);
void cards_reset(void);
// OP_CARDS_SETUP operands: rival kind, name, avatar body, avatar emo, n, n x (cycles, state, kind, pc)
void cards_setup(const int32_t *args);
// OP_CARDS: start a new game, or resume after an interruption label returned
void cards_enter(void);
bool cards_active(void);
int cards_state(void);
// returns CARDS_CALL / CARDS_JUMP with *label = pc to go to
int cards_update(u32 kd, const touchPosition *tp, int32_t *label);
void cards_draw_bottom(void);
// table underlay for the top screen (registered with scene_set_underlay)
void cards_draw_underlay(float eye, float slider);
