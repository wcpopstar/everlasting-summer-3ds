// Cutscene player (renpy.movie_cutscene)
#pragma once
#include <3ds.h>
#include <citro2d.h>
#include <stdbool.h>

bool movie_start(const char *base);  // path without extension (".vid" + ".ogg")
bool movie_update(u32 kd);           // true when finished or skipped
void movie_draw(void);               // top screen, 2D at the screen plane
void movie_stop(void);
void movie_gc(void);  // call after C3D_FrameBegin
bool movie_playing(void);
