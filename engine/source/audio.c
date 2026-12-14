#include "audio.h"

#include <3ds.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern void cards_log(const char *fmt, ...);  // main.c debug log
#include <tremor/ivorbisfile.h>

#define NCHAN 12  // named channels (music, ambience, sound*, movie...); NDSP has 24
#define NBUF 3
#define BUF_SAMPLES 4096  // per wavebuf, per channel (stereo frames)
#define IOBUF (16 * 1024)

typedef struct {
    char name[16];
    bool active, loop, stopping;
    FILE *fp;
    char *iobuf;  // big stdio buffer: tremor reads in small chunks, SD access is slow
    OggVorbis_File vf;
    int channels, rate;
    ndspWaveBuf wb[NBUF];
    s16 *pcm;
    float vol, user_vol;
    u64 fade_start;
    int fade_ms, fade_dir;  // +1 in, -1 out
} Chan;

static Chan g_ch[NCHAN];
static bool g_ok;
static volatile u32 g_underruns, g_buffers;
static volatile float g_master_music = 1.0f, g_master_sound = 1.0f;  // player settings
static volatile u64 g_decode_ticks;  // stats for the debug log
static Thread g_thread;
static volatile bool g_quit;
static LightEvent g_event;
static LightLock g_lock;

static void ndsp_cb(void *arg)
{
    (void)arg;
    LightEvent_Signal(&g_event);
}

static void chan_close(Chan *c, int idx)
{
    ndspChnWaveBufClear(idx);
    if (c->fp) ov_clear(&c->vf);  // closes fp
    c->fp = NULL;
    free(c->iobuf);
    c->iobuf = NULL;
    c->active = false;
}

static bool fill(Chan *c, ndspWaveBuf *wb)
{
    int bytes_per_frame = 2 * c->channels;
    char *dst = (char *)wb->data_pcm16;
    int want = BUF_SAMPLES * bytes_per_frame, got = 0, empty_loops = 0, holes = 0;
    u64 t0 = svcGetSystemTick();
    while (got < want) {
        int bs;
        long r = ov_read(&c->vf, dst + got, want - got, &bs);
        if (r == OV_HOLE && ++holes < 8) continue;  // damaged page: skip it, keep playing
        if (r <= 0) {
            // loop back; a file that yields nothing right after a rewind would spin forever
            if (r == 0 && c->loop && empty_loops++ < 1 && ov_pcm_seek(&c->vf, 0) == 0) continue;
            break;
        }
        got += r;
        empty_loops = 0;
    }
    g_decode_ticks += svcGetSystemTick() - t0;
    g_buffers++;
    if (got == 0) return false;
    wb->nsamples = got / bytes_per_frame;
    DSP_FlushDataCache(wb->data_pcm16, got);
    return true;
}

static void update_volume(Chan *c, int idx)
{
    float v = 1.0f;
    if (c->fade_ms > 0) {
        float t = (float)(osGetTime() - c->fade_start) / c->fade_ms;
        if (t >= 1.0f) {
            t = 1.0f;
            c->fade_ms = 0;
            if (c->fade_dir < 0) {
                chan_close(c, idx);
                return;
            }
        }
        v = c->fade_dir > 0 ? t : 1.0f - t;
    } else if (c->fade_dir < 0) {
        chan_close(c, idx);
        return;
    }
    c->vol = v;
    float mix[12] = {0};
    bool music = !strcmp(c->name, "music") || !strcmp(c->name, "movie");
    mix[0] = mix[1] = v * c->user_vol * (music ? g_master_music : g_master_sound);
    ndspChnSetMix(idx, mix);
}

static void audio_thread(void *arg)
{
    (void)arg;
    while (!g_quit) {
        LightLock_Lock(&g_lock);
        for (int i = 0; i < NCHAN; i++) {
            Chan *c = &g_ch[i];
            if (!c->active) continue;
            update_volume(c, i);
            if (!c->active) continue;
            bool any_playing = false;
            int done = 0;
            for (int b = 0; b < NBUF; b++)
                if (c->wb[b].status == NDSP_WBUF_DONE) done++;
            if (done == NBUF && !c->stopping) g_underruns++;  // every queued buffer ran dry
            for (int b = 0; b < NBUF; b++) {
                ndspWaveBuf *wb = &c->wb[b];
                if (wb->status == NDSP_WBUF_DONE || wb->status == NDSP_WBUF_FREE) {
                    if (!c->stopping && fill(c, wb)) {
                        ndspChnWaveBufAdd(i, wb);
                        any_playing = true;
                    } else {
                        c->stopping = true;
                    }
                } else {
                    any_playing = true;
                }
            }
            if (!any_playing) chan_close(c, i);
        }
        LightLock_Unlock(&g_lock);
        LightEvent_Wait(&g_event);
    }
}

bool audio_init(void)
{
    if (R_FAILED(ndspInit())) {
        cards_log("ndspInit failed (dspfirm.cdc missing?)\n");
        return false;
    }
    ndspSetOutputMode(NDSP_OUTPUT_STEREO);
    LightEvent_Init(&g_event, RESET_ONESHOT);
    LightLock_Init(&g_lock);
    for (int i = 0; i < NCHAN; i++) {
        g_ch[i].pcm = linearAlloc(BUF_SAMPLES * 4 * NBUF);
        g_ch[i].user_vol = 1.0f;
    }
    ndspSetCallback(ndsp_cb, NULL);
    s32 prio = 0x30;
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    g_thread = threadCreate(audio_thread, NULL, 32 * 1024, prio - 1, -2, false);
    g_ok = g_thread != NULL;
    return g_ok;
}

void audio_exit(void)
{
    if (!g_ok) return;
    g_quit = true;
    LightEvent_Signal(&g_event);
    threadJoin(g_thread, U64_MAX);
    threadFree(g_thread);
    for (int i = 0; i < NCHAN; i++) {
        if (g_ch[i].active) chan_close(&g_ch[i], i);
        linearFree(g_ch[i].pcm);
    }
    ndspExit();
}

static int chan_index(const char *name, bool create)
{
    int free_i = -1;
    for (int i = 0; i < NCHAN; i++) {
        if (!strcmp(g_ch[i].name, name)) return i;
        if (!g_ch[i].name[0] && free_i < 0) free_i = i;
    }
    if (!create || free_i < 0) return -1;
    snprintf(g_ch[free_i].name, sizeof g_ch[free_i].name, "%s", name);
    return free_i;
}

void audio_play(const char *channel, const char *path, int fadein_ms, bool loop)
{
    if (!g_ok) return;
    LightLock_Lock(&g_lock);
    int i = chan_index(channel, true);
    if (i < 0) goto out;
    Chan *c = &g_ch[i];
    if (c->active) chan_close(c, i);
    c->fp = fopen(path, "rb");
    if (!c->fp) {
        cards_log("ERROR no audio %s\n", path);
        goto out;
    }
    c->iobuf = malloc(IOBUF);
    if (c->iobuf) setvbuf(c->fp, c->iobuf, _IOFBF, IOBUF);
    if (ov_open(c->fp, &c->vf, NULL, 0) < 0) {
        fclose(c->fp);
        c->fp = NULL;
        free(c->iobuf);
        c->iobuf = NULL;
        goto out;
    }
    vorbis_info *vi = ov_info(&c->vf, -1);
    c->channels = vi->channels > 1 ? 2 : 1;
    c->rate = vi->rate;
    c->loop = loop;
    c->stopping = false;
    c->fade_ms = fadein_ms;
    c->fade_dir = fadein_ms > 0 ? 1 : 0;
    c->fade_start = osGetTime();

    ndspChnReset(i);
    ndspChnSetInterp(i, NDSP_INTERP_LINEAR);
    ndspChnSetRate(i, (float)c->rate);
    ndspChnSetFormat(i, c->channels == 2 ? NDSP_FORMAT_STEREO_PCM16 : NDSP_FORMAT_MONO_PCM16);
    memset(c->wb, 0, sizeof c->wb);
    for (int b = 0; b < NBUF; b++) {
        c->wb[b].data_pcm16 = c->pcm + b * BUF_SAMPLES * 2;
        c->wb[b].status = NDSP_WBUF_FREE;
    }
    c->active = true;
    update_volume(c, i);
    for (int b = 0; b < NBUF; b++)
        if (fill(c, &c->wb[b])) ndspChnWaveBufAdd(i, &c->wb[b]);
out:
    LightLock_Unlock(&g_lock);
}

void audio_stop(const char *channel, int fadeout_ms)
{
    if (!g_ok) return;
    LightLock_Lock(&g_lock);
    int i = chan_index(channel, false);
    if (i >= 0 && g_ch[i].active) {
        Chan *c = &g_ch[i];
        if (fadeout_ms > 0) {
            c->fade_dir = -1;
            c->fade_ms = fadeout_ms;
            c->fade_start = osGetTime();
        } else {
            chan_close(c, i);
        }
    }
    LightLock_Unlock(&g_lock);
}

void audio_stop_all(void)
{
    for (int i = 0; i < NCHAN; i++)
        if (g_ch[i].name[0]) audio_stop(g_ch[i].name, 0);
}

void audio_set_volume(const char *channel, float vol)
{
    if (!g_ok) return;
    LightLock_Lock(&g_lock);
    int i = chan_index(channel, true);
    if (i >= 0) g_ch[i].user_vol = vol;
    LightLock_Unlock(&g_lock);
}

void audio_reset_volumes(void)
{
    if (!g_ok) return;
    LightLock_Lock(&g_lock);
    for (int i = 0; i < NCHAN; i++) g_ch[i].user_vol = 1.0f;
    LightLock_Unlock(&g_lock);
}

bool audio_ok(void) { return g_ok; }

void audio_stats(char *out, int n)
{
    int act = 0;
    for (int i = 0; i < NCHAN; i++) act += g_ch[i].active;
    // decode time as % of the audio it produced (one buffer = BUF_SAMPLES frames at ~32 kHz)
    float ms = g_decode_ticks / (float)SYSCLOCK_ARM11 * 1000.0f;
    int o = snprintf(out, n, "audio: ok=%d active=%d buffers=%lu underruns=%lu decode=%.0fms",
                     g_ok, act, (unsigned long)g_buffers, (unsigned long)g_underruns, ms);
    for (int i = 0; i < NCHAN && o < n; i++) {
        const Chan *c = &g_ch[i];
        if (!c->active) continue;
        o += snprintf(out + o, n - o, " [%s%s%s v%.2f wb%d%d%d]", c->name, c->stopping ? " stop" : "",
                      c->loop ? " loop" : "", c->vol * c->user_vol, c->wb[0].status, c->wb[1].status, c->wb[2].status);
    }
}

void audio_set_master(float music, float sound)
{
    g_master_music = music;
    g_master_sound = sound;
}
