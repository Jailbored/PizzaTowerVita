/* Sound: FMOD Studio events played from pt.snd (audio.c). */
#ifndef AUDIO_H
#define AUDIO_H

#include <stdint.h>

#define AUDIO_RATE 48000

/* Loads the pack's tables (sound data stays on disk); 0 if the file is missing or bad. */
int audio_init(const char *snd_path);
/* Starts the thread that reads sound data (cpu_mask: Vita affinity, ignored elsewhere). */
void audio_start_io_thread(int cpu_mask);
/* Tools: read sound data inside audio_mix instead (no threads). */
void audio_set_offline(void);
/* tests: write every finished bake (effects rendered into a sound) as raw int16 into dir */
void audio_set_bake_dump(const char *dir);
/* Mixes the next frames (stereo, interleaved) into out; called from the platform's audio thread. */
void audio_mix(int16_t *out, int frames);
void audio_note_underrun(void);
void audio_shutdown(void);
/* for the [perf] line, since the last call: mix time (us), frames mixed, voices, playing events,
 * output underruns */
void audio_stats(uint32_t *mix_us, uint32_t *mixed_frames, int *voices, int *instances, uint32_t *underruns);
/* prints a [sound] line from audio_stats (nothing without sound) */
void audio_log_stats(void);

/* FMOD-like calls used by the game's fmod_* builtins. Handles are 0 for none. */
int audio_event_find(const char *path);
int audio_event_length_ms(int ev);
uint32_t audio_create(int ev);
void audio_start(uint32_t h);
void audio_update(void);   /* the game's fmod_update: starts made since the last one begin */
void audio_stop(uint32_t h, int immediate);
void audio_release(uint32_t h);
int audio_is_playing(uint32_t h);
void audio_set_paused(uint32_t h, int paused);
int audio_get_paused(uint32_t h);
void audio_set_paused_all(int paused);
int audio_set_param(uint32_t h, const char *name, float v, int ignore_seek);
float audio_get_param(uint32_t h, const char *name);
void audio_set_3d(uint32_t h, float x, float y);
void audio_set_timeline_ms(uint32_t h, int ms);
int audio_get_timeline_ms(uint32_t h);
void audio_set_global(const char *name, float v, int ignore_seek);
float audio_get_global(const char *name);
void audio_set_listener(float x, float y);
void audio_oneshot(int ev, int has_pos, float x, float y);

/* tools (sndtest.c): raw decode of sound `wave` from frame `start` */
int audio_debug_decode(int wave, uint32_t start, float *out, int frames);
int audio_debug_wave_count(void);

#endif
