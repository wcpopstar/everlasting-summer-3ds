// Streaming OGG Vorbis playback (tremor) on NDSP channels
#pragma once
#include <stdbool.h>

bool audio_init(void);
void audio_exit(void);
void audio_play(const char *channel, const char *path, int fadein_ms, bool loop);
void audio_stop(const char *channel, int fadeout_ms);
void audio_set_volume(const char *channel, float vol);
void audio_stop_all(void);
void audio_reset_volumes(void);
bool audio_ok(void);
void audio_stats(char *out, int n);
void audio_set_master(float music, float sound);  // 0..1, applied within one audio frame
