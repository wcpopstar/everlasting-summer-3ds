// Cutscene player: LZ11-compressed ETC1 frames (tools/video.py) streamed from SD
// straight into a GPU texture, soundtrack via the audio module.
#include "movie.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "audio.h"

typedef struct {
    char magic[4];
    int32_t nframes, fps, w, h, texw, texh;
} VidHeader;

static FILE *f;
static VidHeader hd;
static uint32_t *offsets;
static uint8_t *buf;
static size_t buf_cap;
static C3D_Tex tex;
static Tex3DS_SubTexture sub;
static bool playing, tex_ok, tex_dead;  // tex_dead: delete once the GPU is done with it
static int cur_frame;
static u64 start;

static void close_all(void)
{
    if (f) fclose(f);
    f = NULL;
    free(offsets);
    offsets = NULL;
    free(buf);
    buf = NULL;
    buf_cap = 0;
    if (tex_ok) tex_dead = true;  // freed by movie_gc() after the next C3D_FrameBegin
    tex_ok = false;
    playing = false;
}

void movie_gc(void)
{
    if (tex_dead) C3D_TexDelete(&tex);
    tex_dead = false;
}

bool movie_start(const char *base)
{
    close_all();
    char path[256];
    snprintf(path, sizeof path, "%s.vid", base);
    f = fopen(path, "rb");
    if (!f) return false;
    if (fread(&hd, sizeof hd, 1, f) != 1 || memcmp(hd.magic, "ES3V", 4) || hd.nframes <= 0 || hd.fps <= 0) {
        close_all();
        return false;
    }
    offsets = malloc((hd.nframes + 1) * sizeof(uint32_t));
    if (!offsets || fread(offsets, sizeof(uint32_t), hd.nframes + 1, f) != (size_t)hd.nframes + 1) {
        close_all();
        return false;
    }
    if (tex_dead && tex.width == hd.texw && tex.height == hd.texh) {
        tex_dead = false;  // previous cutscene's texture is still alive: reuse it
    } else {
        movie_gc();
        if (!C3D_TexInit(&tex, hd.texw, hd.texh, GPU_ETC1)) {
            close_all();
            return false;
        }
    }
    tex_ok = true;
    C3D_TexSetFilter(&tex, GPU_LINEAR, GPU_LINEAR);
    memset(tex.data, 0, tex.size);
    C3D_TexFlush(&tex);
    sub = (Tex3DS_SubTexture){(u16)hd.w, (u16)hd.h, 0.0f, 1.0f, (float)hd.w / hd.texw, 1.0f - (float)hd.h / hd.texh};
    snprintf(path, sizeof path, "%s.ogg", base);
    audio_play("movie", path, 0, false);
    cur_frame = -1;
    start = osGetTime();
    playing = true;
    return true;
}

static void load_frame(int i)
{
    size_t n = offsets[i + 1] - offsets[i];
    if (n > buf_cap) {
        free(buf);
        buf = malloc(n);
        buf_cap = buf ? n : 0;
        if (!buf) return;
    }
    if (fseek(f, offsets[i], SEEK_SET) || fread(buf, 1, n, f) != n) return;
    decompress(tex.data, tex.size, NULL, buf, n);
    C3D_TexFlush(&tex);
    cur_frame = i;
}

bool movie_update(u32 kd)
{
    if (!playing) return true;
    if (kd & (KEY_A | KEY_B | KEY_START | KEY_TOUCH)) {
        movie_stop();
        return true;
    }
    int i = (int)((osGetTime() - start) * hd.fps / 1000);
    if (i >= hd.nframes) {
        movie_stop();
        return true;
    }
    if (i != cur_frame) load_frame(i);
    return false;
}

void movie_draw(void)
{
    if (!playing || cur_frame < 0) return;
    C2D_Image img = {&tex, &sub};
    C2D_DrawImageAt(img, (400 - hd.w) / 2.0f, (240 - hd.h) / 2.0f, 0.5f, NULL, 1.0f, 1.0f);
}

void movie_stop(void)
{
    if (playing) audio_stop("movie", 300);
    close_all();
}

bool movie_playing(void) { return playing; }
