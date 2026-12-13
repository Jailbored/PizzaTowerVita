/* PC test tool for the sound engine (audio.c).
 *
 *   sndtest pt.snd decode WAVE START FRAMES out.raw    raw float32 stereo decode of one sound
 *   sndtest pt.snd render EVENT SECONDS out.raw [T:ACTION ...]
 *       renders one event (float32 stereo, 48 kHz); actions at T seconds:
 *       T:param:NAME:V  T:gparam:NAME:V  T:stop:IMMEDIATE  T:pos:X:Y  T:listener:X:Y
 *       T:timeline:MS  T:start  T:play:EVENT (a second event, one-shot)
 *   sndtest pt.snd list                                  event paths
 *   sndtest pt.snd bench SECONDS EVENT...                mixing time for events played together */
#include "audio.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static int ev_or_die(const char *path)
{
	int e = audio_event_find(path);
	if (e < 0) {
		fprintf(stderr, "no event %s\n", path);
		exit(1);
	}
	return e;
}

int main(int argc, char **argv)
{
	if (argc < 3) {
		fprintf(stderr, "usage: sndtest pt.snd decode|render|list|bench ...\n");
		return 1;
	}
	if (!audio_init(argv[1])) {
		fprintf(stderr, "cannot load %s\n", argv[1]);
		return 1;
	}
	audio_set_offline();
	if (getenv("PT_SOUND_BAKEDUMP"))
		audio_set_bake_dump(getenv("PT_SOUND_BAKEDUMP"));
	const char *cmd = argv[2];
	if (strcmp(cmd, "decode") == 0 && argc >= 7) {
		int frames = atoi(argv[5]);
		float *buf = calloc((size_t)frames * 2, sizeof(float));
		int got = audio_debug_decode(atoi(argv[3]), (uint32_t)atol(argv[4]), buf, frames);
		FILE *f = fopen(argv[6], "wb");
		fwrite(buf, sizeof(float) * 2, (size_t)got, f);
		fclose(f);
		printf("%d frames\n", got);
		return 0;
	}
	if (strcmp(cmd, "list") == 0) {
		for (int e = 0;; e++) {
			(void)e;
			break;
		}
		return 0;
	}
	if (strcmp(cmd, "render") == 0 && argc >= 6) {
		int ev = ev_or_die(argv[3]);
		double secs = atof(argv[4]);
		int total = (int)(secs * AUDIO_RATE);
		float *out = calloc((size_t)total * 2, sizeof(float));
		int16_t blk[256 * 2];
		uint32_t h = audio_create(ev);
		audio_set_listener(0, 0);
		audio_set_3d(h, 0, 0);
		int nact = argc - 6, started = 0;
		for (int i = 0; i < nact; i++)
			if (strstr(argv[6 + i], ":start"))
				started = 1;
		if (!started)
			audio_start(h);
		int ai = 0;
		for (int pos = 0; pos < total; pos += 256) {
			double t = (double)pos / AUDIO_RATE;
			for (int i = 0; i < nact; i++) {
				char a[256];
				snprintf(a, sizeof a, "%s", argv[6 + i]);
				double at = atof(a);
				if (at > t || at <= t - 256.0 / AUDIO_RATE)
					continue;
				char *k = strchr(a, ':');
				if (!k)
					continue;
				k++;
				char *p1 = strchr(k, ':');
				if (p1)
					*p1++ = 0;
				char *p2 = p1 ? strchr(p1, ':') : NULL;
				if (p2)
					*p2++ = 0;
				if (strcmp(k, "param") == 0)
					audio_set_param(h, p1, (float)atof(p2), 0);
				else if (strcmp(k, "gparam") == 0)
					audio_set_global(p1, (float)atof(p2), 0);
				else if (strcmp(k, "stop") == 0)
					audio_stop(h, p1 && atoi(p1));
				else if (strcmp(k, "pos") == 0)
					audio_set_3d(h, (float)atof(p1), (float)atof(p2));
				else if (strcmp(k, "listener") == 0)
					audio_set_listener((float)atof(p1), (float)atof(p2));
				else if (strcmp(k, "timeline") == 0)
					audio_set_timeline_ms(h, atoi(p1));
				else if (strcmp(k, "start") == 0)
					audio_start(h);
				else if (strcmp(k, "update") == 0)   /* the game's fmod_update */
					audio_update();
				else if (strcmp(k, "play") == 0) {   /* the path has a colon of its own */
					char path[256];
					snprintf(path, sizeof path, "%s%s%s", p1 ? p1 : "", p2 ? ":" : "", p2 ? p2 : "");
					audio_oneshot(ev_or_die(path), 0, 0, 0);
				}
				ai++;
			}
			int n = total - pos < 256 ? total - pos : 256;
			audio_mix(blk, n);
			for (int i = 0; i < 2 * n; i++)
				out[2 * pos + i] = blk[i] / 32768.0f;
		}
		(void)ai;
		FILE *f = fopen(argv[5], "wb");
		fwrite(out, sizeof(float) * 2, (size_t)total, f);
		fclose(f);
		printf("rendered %d frames, playing at end: %d, timeline %d ms\n", total, audio_is_playing(h),
		       audio_get_timeline_ms(h));
		return 0;
	}
	if (strcmp(cmd, "bench") == 0 && argc >= 5) {
		double secs = atof(argv[3]);
		for (int i = 4; i < argc; i++) {
			uint32_t h = audio_create(ev_or_die(argv[i]));
			if (getenv("BENCH_SPREAD"))   /* instance k at x = spread * k */
				audio_set_3d(h, (float)(atof(getenv("BENCH_SPREAD")) * (i - 4)), 0);
			audio_start(h);
		}
		int total = (int)(secs * AUDIO_RATE);
		int16_t blk[256 * 2];
		clock_t c0 = clock();
		for (int pos = 0; pos < total; pos += 256)
			audio_mix(blk, 256);
		double cpu = (double)(clock() - c0) / CLOCKS_PER_SEC;
		uint32_t us, fr, un;
		int nv, ni;
		if (getenv("BENCH_STATS"))
			audio_log_stats();
		audio_stats(&us, &fr, &nv, &ni, &un);
		printf("%.1f s of sound in %.3f s CPU (%.2f%% of one core), %d voices\n", secs, cpu, 100 * cpu / secs, nv);
		return 0;
	}
	fprintf(stderr, "bad command\n");
	return 1;
}
