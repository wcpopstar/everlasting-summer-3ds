// Gallery of illustrations (CG) and backgrounds, unlocked as the story shows them
#pragma once
#include <3ds.h>
#include <citro2d.h>
#include <stdbool.h>

#include "script.h"

void gallery_init(const Script *s);
void gallery_mark(int img);  // an image was shown in the story
void gallery_mark_music(const char *path);  // a track was played in the story (path in the data dir)
void gallery_save(void);
void gallery_open(void);
bool gallery_update(u32 kd, const touchPosition *tp);  // false: closed
bool gallery_is_open(void);
void gallery_gc(void);  // after C3D_FrameBegin
void gallery_draw_top(float eye, float slider);
void gallery_draw_bottom(void);
