/* Sound engine: plays the game's FMOD Studio events from pt.snd (made by runtime/sndconv.py).
 *
 * What it models (see notes/fmod_banks.md for where each piece comes from):
 * - an event instance has a timeline position (48 kHz frames) and its own parameter values;
 *   instruments placed on the timeline play while the playhead is inside their region and are
 *   cut at its end; a playhead that jumps into a region starts the sound at the matching point;
 * - transitions: markers (jump when the playhead passes), loop regions (jump back at the end)
 *   and transition regions (jump while inside), each with optional parameter conditions and an
 *   optional crossfade;
 * - volume: instrument volume, the bus chain up to the master bus, automation curves driven by
 *   parameters or by the timeline, the event's attack/release envelope;
 * - 3D events: distance rolloff and left/right panning from the event's spatializer settings;
 * - random pitch on instruments.
 * Effects (EQ, echo, reverb, pitch shift ...) are not applied yet.
 *
 * Threads: the platform's audio thread calls audio_mix; the game thread calls the audio_* event
 * functions; a loader thread reads sound data. One lock guards everything; the mixer holds it for
 * one 256-frame block at a time.
 *
 * Sound data: short sounds (16 MB) are read into memory once at start. Long ones (music) are
 * loaded whole into a cache when first played, 64 KB at a time starting where playback starts,
 * so later loops and jumps need no reads. */
#include "audio.h"
#include "audio_pan.h"
#include "audio_vorbis.h"
#include "audio_fx.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef __vita__
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
typedef SceKernelLwMutexWork Mutex;
static void mx_init(Mutex *m) { sceKernelCreateLwMutex(m, "pt_audio", 0, 0, NULL); }
static void mx_lock(Mutex *m) { sceKernelLockLwMutex(m, 1, NULL); }
static void mx_unlock(Mutex *m) { sceKernelUnlockLwMutex(m, 1); }
static int mx_trylock(Mutex *m) { return sceKernelTryLockLwMutex(m, 1) == 0; }
static uint64_t now_us(void) { return sceKernelGetProcessTimeWide(); }
static void sleep_ms(int ms) { sceKernelDelayThread((SceUInt)ms * 1000); }
#elif defined(_WIN32)
#include <windows.h>
typedef CRITICAL_SECTION Mutex;
static void mx_init(Mutex *m) { InitializeCriticalSection(m); }
static void mx_lock(Mutex *m) { EnterCriticalSection(m); }
static void mx_unlock(Mutex *m) { LeaveCriticalSection(m); }
static int mx_trylock(Mutex *m) { return TryEnterCriticalSection(m) != 0; }
static uint64_t now_us(void)
{
	LARGE_INTEGER f, c;
	QueryPerformanceFrequency(&f);
	QueryPerformanceCounter(&c);
	return (uint64_t)(c.QuadPart * 1000000.0 / f.QuadPart);
}
static void sleep_ms(int ms) { Sleep((DWORD)ms); }
#else
#include <pthread.h>
#include <time.h>
#include <unistd.h>
typedef pthread_mutex_t Mutex;
static void mx_init(Mutex *m) { pthread_mutex_init(m, NULL); }
static void mx_lock(Mutex *m) { pthread_mutex_lock(m); }
static void mx_unlock(Mutex *m) { pthread_mutex_unlock(m); }
static int mx_trylock(Mutex *m) { return pthread_mutex_trylock(m) == 0; }
static uint64_t now_us(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000u + (uint64_t)t.tv_nsec / 1000u;
}
static void sleep_ms(int ms) { usleep((useconds_t)ms * 1000); }
#endif

/* ------------------------------------------------------------------ pack tables */

typedef struct { uint32_t channels, setup, frames, off, len, seek_first, seek_n, resident; } SWave;
typedef struct { uint32_t gran, off; } SSeek;
typedef struct { uint32_t name; float min, max, def; uint32_t flags; } SParm;
typedef struct { float x, y, shape; } SCpt;
typedef struct { uint32_t first, n, timeline; } SCurve;
typedef struct { float x, y; } SMpt;
typedef struct { uint32_t first, n; } SMap;
typedef struct { uint32_t curve, src, pad; } SAuto;
typedef struct { uint32_t kind, prop; float amount; uint32_t a; float v[10]; } SMod;
typedef struct { uint32_t id, map, af, an, mf, mn; } SProp;
typedef struct { uint32_t type, pf, pn, propf, propn; } SFx;
typedef struct { uint32_t ev; float db; } SDetGain;
typedef struct { uint32_t kind, parent; float volume; uint32_t fxf, fxn, pf, pn; } SBus;
typedef struct { uint32_t kind, ref; float volume, pitch; uint32_t start, bus, mode, lf, ln, pf, pn, flags;
                 int32_t loops; } SInst;
typedef struct { uint32_t inst, start, len; } SPlace;
typedef struct { uint32_t pos, len, name, pad; } SMark;
typedef struct { uint32_t op, param; float lo, hi; } SCond;
typedef struct { uint32_t dest, a, b, cf, cn; float prob; uint32_t flags, fade; } STran;
typedef struct { uint32_t pf, pn, mf, mn, tf, tn; } STl;
typedef struct { uint32_t tran, bus, curve, dir; } STFad;
/* sustain point with a condition: the timeline stops at pos while the parameter is in [lo, hi] */
typedef struct { uint32_t tl, pos, param; float lo, hi; } SSus;   /* a track's fade in a transition */
typedef struct { uint32_t path, tl, mbus, ibus, flags, length, parf, parn;
                 float smin, smax, ssize, sminext, srolloff; uint32_t guid[4]; } SEvent;

#define NONE 0xFFFFFFFFu
#define PROP_VOLUME 0
#define PROP_PITCH 1
#define PROP_FADE 4
#define PARAM_GLOBAL 4
#define EV_ONESHOT 1
#define EV_3D 2
#define EV_STREAM 4   /* plays a streamed waveform (sndconv): transitions see parameters late */
/* FMOD's scheduler runs ahead of the sound on events with streamed waveforms, by twice its
 * streaming schedule delay (8192 samples by default; measured with the game's fmodstudio.dll:
 * 2048 -> 0.17 s, 8192 -> 0.43 s, 16384 -> 0.77 s from a parameter change to the title music's
 * jump, and streamed music starts ~0.35 s after sfx do). So on these a parameter change takes a
 * transition that much later: the lights-on music of the main menu, pizzaface's phases, etc. */
/* and they start later than other events: 0.128 s after sfx (paced in real time: 0.299 s after
 * the call vs 0.171 s for sfx), and only once their streams are loaded: FMOD waits for the data
 * while ours used to keep time and drop what it could not play yet, so music read from the
 * memory card began a little way into the song. Waits at most STREAM_WAIT_MAX for the data. */
#define STREAM_START_DELAY 6144   /* also how late a sustain point sees a parameter (the intro's
                                   * music cue: 0.13 s after the change in FMOD, relative to sfx) */
#define STREAM_WAIT_MAX 144000
#define STREAM_SOON 48000       /* tracks starting within this on the timeline are loaded ahead */
#define STREAM_READY 16384      /* bytes a voice needs loaded to begin (~1 s of music) */
#define STREAM_LOOKAHEAD 18000   /* 0.375 s: the title music's jump is 0.548 s after the change in
                                  * FMOD, sfx start 0.17 s after the call there (both ~0 here) */

/* ------------------------------------------------------------------ runtime state */

#define BLOCK 256
#define MAX_INST 2048
#define MAX_VOICES 64
#define MAX_PARAMS 32
#define MAX_PLACES 64
#define RS_CAP 600
#define MUSIC_AHEAD 2048  /* music is decoded up to this far ahead in quiet blocks (audio_mix) */
#define FIFO_N 4096       /* decoded frames buffered per voice (power of two) */
#define REAL_MAX 40       /* most voices decoded at once; the mixer lowers this when it runs short of time */
#define REAL_MIN 8
#define CHUNK 32768
#define MAX_STREAMS 24
#define STREAM_BUDGET (24u << 20)   /* music cache; more is allowed while all of it is playing */
/* random modulators spread over amount % of the property's range, centred: instrument pitch has a
 * 48 semitone range, the pitch shifter's pitch 24 (measured with the game's DLL: beerhit 12 ->
 * +-2.9 st, collect 8 -> +-1 st, step 18 -> +-2.2 st) */
#define AUDIO_RANDOM_PITCH_SCALE 0.48f
#define FX_RANDOM_PITCH_SCALE 0.24f

/* effect graph of an event: the buses between its instruments and its master bus */
#define GN 12
#define GFX 4
typedef struct {
	int n;
	uint32_t bus[GN];
	int parent[GN];        /* node index, -1 = the event's output */
	int chans[GN];
	int order[GN];         /* children before parents */
	int nfx[GN];
	uint32_t fx[GN][GFX];  /* effects run here (supported types, in signal order) */
	int prepan[GN];        /* effects before the panner (the rest run after it); -1 = no panner */
} EvGraph;

/* Pitch shifters left at pitch 1 with a random modulator only detune each play (collect, step,
 * the voices, ...): they play as a change of the voices' rate (a few % shorter or longer)
 * instead of an FFT each; on the Vita a dozen overlapping collects took a whole core. */
#define NDET 4
typedef struct {
	int n;
	uint32_t bus[NDET], fx[NDET];
	float db;              /* level FMOD's FFT shifter adds on this event (DGAN) */
} EvDetune;

typedef struct {
	float buf[GN][2][BLOCK];
	float gprev[GN];
	int used[GN], tail[GN];
	FxState *st[GN][GFX];
	float rnd[GN][GFX];    /* random modulation of the pitch shifter's pitch, semitones */
} InstFx;

typedef struct {
	int used, wave;
	uint8_t *buf;
	uint32_t len, nchunks, nloaded;
	uint8_t *loaded;
	int refs, busy, want;
	uint64_t last_use;
	uint64_t pre_until;    /* a track coming up on a timeline (prefetch_ahead): until this tick, */
	uint32_t pre_c0, pre_c1;   /* these chunks are loaded without a voice on it */
} Stream;

/* Baked effects. On the console an FFT pitch shifter takes ~10% of a core per channel and an EQ
 * or reverb a few %, per playing event (bellcollect, comboup, ratsniff: up to 55% in Ancient
 * Cheese). Most sound effects' effects never change (no automation, no random), so each sound is
 * run through its bus effects once, on the loader thread, and later plays are plain sounds that
 * skip the effect graph. Exact for the linear effects (EQ, reverb, echo...); the pitch shifter
 * is close (it is not linear, and pitch changes now come after it). The first play of each sound
 * runs live while it is being made. */
enum { BAKE_QUEUED, BAKE_RUNNING, BAKE_READY, BAKE_FAILED };
#define MAX_BAKES 1024
#define BAKE_BUDGET g.bake_budget       /* bytes (32 MB; the Vita heap has ~110 MB never used) */
#define BAKE_TAIL (48000u * 3)        /* longest effect tail kept */
#define BAKE_MAX_FRAMES (48000u * 8)  /* longest sound baked */
/* FMOD builds an event's effect graph on its first mix block and starts the event's sounds on the
 * next one, at the position they would have reached (kept in time): sounds whose bus has effects
 * lose their first block, 1024 frames with FMOD's default buffer (the game sets none). Measured
 * offline with the game's fmodstudio.dll; plain sounds start whole. bellcollect's click is in
 * that block (most of its brightness after the pitch shifter). */
#define FMOD_START_DROP 1024u
typedef struct {
	uint32_t ev, bus, wave;
	uint32_t len;                    /* frames of the sound used: its region can end before it */
	uint32_t s0;                     /* frame the play starts at (instrument start offset) */
	int state;                       /* atomic: BAKE_* */
	int16_t *pcm;
	uint32_t frames;
	int ch;
} Bake;

typedef struct {
	int active;
	int inst;          /* owning instance slot */
	int place;         /* PLAC index; -1 once detached (fading out after a jump) */
	int sub;           /* INST played (the placed one or the entry a multi instrument picked) */
	uint32_t wave;
	VvDecoder *dec;
	int dec_setup;
	Stream *st;        /* NULL for sounds kept in memory */
	uint32_t rd;       /* byte offset of the next packet in the sound's data */
	uint32_t wpos;     /* sound frame of the next frame to deliver */
	int skip;          /* decoded frames still to drop */
	float *pk[2];
	int pk_n, pk_i;
	int loops;         /* loops left (-1 forever) */
	int ended;
	/* decoded frames waiting to be played: filled ahead by the mixer thread with the lock released
	 * (see audio_mix), so the game never waits while Vorbis is being decoded */
	float *fq[2];
	uint32_t fr, fw;   /* ring read / write counts */
	int busy;          /* being filled with the lock released */
	int dead;          /* freed while busy: freed for real once the fill is done */
	int virt;          /* virtual: too quiet to be among the voices decoded; only keeps time */
	double vpos;       /* sound frame while virtual */
	float in[2][RS_CAP];
	int in_n;
	double in_pos, rate;
	float rand_st;     /* random pitch offset, semitones */
	float xf, xf_step; /* crossfade gain */
	uint32_t xtrack;   /* track (bus of the placed instrument), for transition fade curves */
	uint32_t xfc1;     /* fade curve + 1 (0 = none): xf follows it, xft frames into the transition */
	uint32_t xft;
	float gm[4];       /* output gains at the end of the last block (see spatial) */
	int fresh;
	float gv;          /* graph mixing: gain into its bus at the end of the last block (-1 = none yet) */
	int pcm_state;     /* decoded-sound cache: PCM_* (0 = not looked up yet) */
	Bake *bk;          /* plays a baked sound (effects included): no graph */
	uint32_t mute;     /* output frames still silenced: FMOD's dropped start (FMOD_START_DROP) */
} Voice;

/* Decoded-sound cache: short sounds kept in memory are decoded once, while their first play
 * runs from the start (the frames it decodes are kept), and later plays copy from it instead of
 * running Vorbis again (a row of collects decoded a dozen sounds at once). Only the mixer
 * thread fills and reads it; refs also drop in voice_free, which the game's calls can run. */
/* PREFIX: reads what a cut-short capture kept, then decodes and keeps the rest */
enum { PCM_NONE = 3, PCM_READ = 1, PCM_CAPTURE = 2, PCM_PREFIX = 4 };
#define PCM_BUDGET g.pcm_budget        /* bytes of 16-bit frames: 6 MB (PT_SOUND_PCM_KB for tests) */
#define PCM_MAX_FRAMES (48000u * 3)    /* longest sound kept */
typedef struct {
	int16_t *pcm;
	uint32_t frames, filled, last;
	int ch, complete, capturing;
	int refs, abandoned;   /* atomic: refs from voices reading it; the capturing voice went away */
} PcmEnt;

enum { ST_FREE, ST_CREATED, ST_PLAYING, ST_STOPPING, ST_STOPPED };

typedef struct {
	int state;
	uint32_t gen;
	int ev;
	int released, paused;
	int hold;              /* started this frame: waits for the game's fmod_update (audio_update) */
	uint32_t pos;          /* timeline frame */
	uint32_t arrived;      /* position the last jump landed on (markers there do not fire again) */
	uint32_t xtran, xt0, xtlen;   /* transition in progress (xtlen 0 = none): sounds starting in it fade in */
	float pv[MAX_PARAMS];
	float pt[MAX_PARAMS];   /* targets: pv moves to them at the parameter's seek speed */
	/* EV_STREAM events: the values their transition conditions see, STREAM_LOOKAHEAD frames
	 * late (params_delay): cv; the newest value waiting, qv, becomes cv in qn frames */
	float cv[MAX_PARAMS], qv[MAX_PARAMS];
	uint32_t qn[MAX_PARAMS];
	/* the same for sustain points, STREAM_START_DELAY late */
	float sv[MAX_PARAMS], sq[MAX_PARAMS];
	uint32_t sn[MAX_PARAMS];
	int cv_ok;
	uint32_t pre_n;        /* EV_STREAM events: frames waited at the start (inst_preroll) */
	int pre_done;
	float x, y;
	float env, env_step;   /* attack / release envelope */
	uint8_t trig[MAX_PLACES];
	float det_st[NDET];    /* this play's detune per EvDetune entry, semitones */
	InstFx *fx;            /* effect state (events with effects) */
} Inst;

static struct {
	int ok;
	FILE *f;
	uint32_t data_off, res_bytes;
	uint8_t *tables;
	const char *strs;
	SWave *wave; int nwave;
	SSeek *seek;
	SParm *parm; int nparm;
	SCpt *cpt; SCurve *curve; SMpt *mpt; SMap *map; SAuto *autom; SMod *mod; SProp *prop;
	SFx *fx; int nfx; SBus *bus; int nbus;
	uint8_t *fx_off;       /* per effect: bypassed */ SInst *inst; int ninst; SPlace *place; SMark *mark; SCond *cond;
	STran *tran; STl *tl; SEvent *ev; int nev;
	uint32_t *pool;
	float *epar;
	VvTemplate *tmpl[4][3];   /* per setup, per channel count */
	uint32_t *setup_crc; int nsetup;
	const uint8_t **setup_data; int *setup_len;
	/* derived */
	uint32_t *ev_end;         /* timeline length in frames */
	uint32_t *ev_attack, *ev_release;
	int *hash; int hash_n;
	/* state */
	Mutex mx;
	uint8_t *res;
	volatile int res_ready;
	int offline;
	int trace;   /* PT_SOUND_TRACE: log event starts */
	char bake_dump[200];   /* tests: folder each finished bake is written to (audio_set_bake_dump) */
	int norand, nofx;
	Stream streams[MAX_STREAMS];
	uint32_t stream_bytes;
	Inst in[MAX_INST];
	Voice voice[MAX_VOICES];
	VvDecoder *free_dec[4][MAX_VOICES]; int nfree_dec[4];
	float gval[MAX_PARAMS];
	float gtgt[MAX_PARAMS];   /* targets of gval (seek speed) */
	const float *pseek; int npseek;   /* seek speed per parameter, units per second (PSEK) */
	uint8_t seekp[MAX_PARAMS]; int nseekp;   /* the parameters with one */
	float lx, ly;
	int real_cap, fixed_cap;   /* voices decoded at once now (REAL_MIN..REAL_MAX) */
	float load;            /* mixing time / playing time, smoothed */
	int nvirt_max, nreal_max;   /* for the [sound] line */
	/* the limiter on the sound-effects group (FMOD: a limiter effect on that group bus) */
	uint8_t *ev_lim;       /* per event: routed through it */
	EvGraph **evg;         /* per event: effect graph, NULL without effects */
	EvDetune **evdet;      /* per event: detune-only pitch shifters, NULL without */
	SDetGain *dgan; int ndgan;   /* their level against FMOD's shifter, per event */
	STFad *tfad; int ntfad;
	SSus *sus; int nsus;         /* (pt.snd from before them has none) */      /* transition fade curves per track (pt.snd from before them has none) */
	float lim_ceiling, lim_release, lim_gain, lim_env;
	uint32_t rng;
	uint64_t tick;
	/* stats */
	uint32_t st_mix_us, st_frames, st_under;
	uint32_t st_pre_max, st_mix_max;       /* longest music start wait (frames), longest mix (us) */
	int st_pre_ev, st_pre_late;
	uint32_t st_dec_us, st_proc_us, *st_ev_us;   /* decoding, event processing (per event) */
	int api_waiting;       /* game calls waiting for the lock (the mixer lets them in between events) */
	PcmEnt *pcm;           /* per wave: decoded-sound cache */
	uint32_t pcm_bytes, st_pcm_hits, st_pcm_misses;
	uint32_t pcm_budget;
	Bake *bake; int nbake;   /* baked sounds; entries are added under the lock, made by the loader */
	uint32_t updates;        /* the game's fmod_update calls so far */
	uint32_t bake_budget;
	uint32_t bake_bytes, st_bake_plays;
	uint8_t *ev_bake;        /* per event: its effects can be baked */
	uint8_t *ev_drop;        /* per event: effects on its buses, so FMOD drops its sounds' first block */
	uint32_t st_wait_us, st_wait_max, st_calls, st_waits;   /* game thread waiting for the mixer's lock */
} g;

static uint32_t rnd(void)
{
	g.rng = g.rng * 1664525u + 1013904223u;
	return g.rng >> 8;
}
static float rndf(void) { return (float)(rnd() & 0xFFFFFF) / 16777216.0f; }
static void build_graphs(void);

static float db2lin(float db) { return db <= -80.0f ? 0.0f : powf(10.0f, db / 20.0f); }
static const char *str_at(uint32_t o) { return g.strs + o; }

/* ------------------------------------------------------------------ loading */

static uint32_t hash_str(const char *s)
{
	uint32_t h = 2166136261u;
	while (*s) {   /* FMOD paths are case-insensitive ("event:/Sfx/..." in places) */
		uint8_t c = (uint8_t)*s++;
		if (c >= 'A' && c <= 'Z')
			c += 32;
		h = (h ^ c) * 16777619u;
	}
	return h;
}

int audio_init(const char *path)
{
	memset(&g, 0, sizeof g);
	mx_init(&g.mx);
	g.rng = 12345;
	FILE *f = fopen(path, "rb");
	if (!f)
		return 0;
	uint8_t head[12];
	if (fread(head, 1, 12, f) != 12 || memcmp(head, "PTSD", 4) != 0) {
		fclose(f);
		return 0;
	}
	uint32_t ver, n;
	memcpy(&ver, head + 4, 4);
	memcpy(&n, head + 8, 4);
	if (ver != 1 || n > 64) {
		fprintf(stderr, "audio: pt.snd version %u is not supported, rebuild it with sndconv.py\n", ver);
		fclose(f);
		return 0;
	}
	struct { char id[4]; uint32_t off, len; } ent[64];
	if (fread(ent, 12, n, f) != n) {
		fclose(f);
		return 0;
	}
	uint32_t tab_end = 0;
	for (uint32_t i = 0; i < n; i++) {
		if (memcmp(ent[i].id, "DATA", 4) == 0)
			g.data_off = ent[i].off;
		else if (ent[i].off + ent[i].len > tab_end)
			tab_end = ent[i].off + ent[i].len;
	}
	g.tables = malloc(tab_end);
	fseek(f, 0, SEEK_SET);
	if (!g.tables || fread(g.tables, 1, tab_end, f) != tab_end) {
		fclose(f);
		return 0;
	}
#define SEC(tag, ptr, cnt, type) do { \
		for (uint32_t i_ = 0; i_ < n; i_++) \
			if (memcmp(ent[i_].id, tag, 4) == 0) { \
				ptr = (type *)(g.tables + ent[i_].off); \
				cnt = (int)(ent[i_].len / sizeof(type)); \
			} \
	} while (0)
	int dummy, nstr = 0, nsetp = 0;
	char *strs = NULL;
	uint8_t *setp = NULL;
	SEC("STRS", strs, nstr, char);
	g.strs = strs;
	SEC("SETP", setp, nsetp, uint8_t);
	SEC("WAVE", g.wave, g.nwave, SWave);
	SEC("SEEK", g.seek, dummy, SSeek);
	SEC("PARM", g.parm, g.nparm, SParm);
	SEC("CPTS", g.cpt, dummy, SCpt);
	SEC("CURV", g.curve, dummy, SCurve);
	SEC("MPTS", g.mpt, dummy, SMpt);
	SEC("MAPS", g.map, dummy, SMap);
	SEC("AUTO", g.autom, dummy, SAuto);
	SEC("MODS", g.mod, dummy, SMod);
	SEC("PROP", g.prop, dummy, SProp);
	SEC("EPAR", g.epar, dummy, float);
	SEC("EFFX", g.fx, g.nfx, SFx);
	SEC("BUSS", g.bus, g.nbus, SBus);
	SEC("INST", g.inst, g.ninst, SInst);
	SEC("PLAC", g.place, dummy, SPlace);
	SEC("MARK", g.mark, dummy, SMark);
	SEC("COND", g.cond, dummy, SCond);
	SEC("TRAN", g.tran, dummy, STran);
	SEC("TIML", g.tl, dummy, STl);
	SEC("EVNT", g.ev, g.nev, SEvent);
	SEC("DGAN", g.dgan, g.ndgan, SDetGain);
	SEC("TFAD", g.tfad, g.ntfad, STFad);
	SEC("SUST", g.sus, g.nsus, SSus);
	SEC("PSEK", g.pseek, g.npseek, float);   /* pt.snd from before seek speeds has none */
	/* effects bypassed in the project: type | 0x10000 (pt.snd from before this flag has none) */
	g.fx_off = calloc((size_t)(g.nfx > 0 ? g.nfx : 1), 1);
	for (int i = 0; i < g.nfx; i++)
		if (g.fx[i].type >> 16) {
			g.fx_off[i] = 1;
			g.fx[i].type &= 0xFFFF;
		}
	SEC("POOL", g.pool, dummy, uint32_t);
#undef SEC
	(void)dummy;
	(void)nstr;
	if (!g.wave || !g.ev || !g.tl || g.nparm > MAX_PARAMS) {
		fclose(f);
		return 0;
	}
	/* Vorbis setup headers: (crc, len, bytes padded to 4) */
	for (int o = 0; o + 8 <= nsetp && g.nsetup < 4;) {
		uint32_t crc, len;
		memcpy(&crc, setp + o, 4);
		memcpy(&len, setp + o + 4, 4);
		const uint8_t *d = setp + o + 8;
		for (int ch = 1; ch <= 2; ch++)
			g.tmpl[g.nsetup][ch] = vv_template(d, (int)len, ch, AUDIO_RATE);
		g.nsetup++;
		o += 8 + (int)((len + 3) & ~3u);
	}
	/* sounds kept in memory: all at the start of the data */
	for (int i = 0; i < g.nwave; i++)
		if (g.wave[i].resident && g.wave[i].off + g.wave[i].len > g.res_bytes)
			g.res_bytes = g.wave[i].off + g.wave[i].len;
	g.res = malloc(g.res_bytes ? g.res_bytes : 1);
	if (!g.res) {
		fclose(f);
		return 0;
	}
	/* per event: timeline length and envelope */
	g.ev_end = calloc((size_t)g.nev, 4);
	g.ev_attack = calloc((size_t)g.nev, 4);
	g.ev_release = calloc((size_t)g.nev, 4);
	for (int e = 0; e < g.nev; e++) {
		const SEvent *ev = &g.ev[e];
		const STl *tl = &g.tl[ev->tl];
		uint32_t end = (uint32_t)((uint64_t)ev->length * AUDIO_RATE / 1000);
		for (uint32_t k = 0; k < tl->pn; k++) {
			const SPlace *p = &g.place[tl->pf + k];
			if (p->start + p->len > end)
				end = p->start + p->len;
		}
		g.ev_end[e] = end;
		if (ev->mbus != NONE) {
			const SBus *b = &g.bus[ev->mbus];
			for (uint32_t k = 0; k < b->pn; k++) {
				const SProp *pr = &g.prop[b->pf + k];
				if (pr->id != PROP_VOLUME)
					continue;
				for (uint32_t m = 0; m < pr->mn; m++) {
					const SMod *md = &g.mod[g.pool[pr->mf + m]];
					if (md->kind != 0)
						continue;
					/* AHDSR: v[2] attack ms, v[5] release ms (hold/decay go to a 0 dB sustain) */
					g.ev_attack[e] = (uint32_t)(md->v[2] * AUDIO_RATE / 1000);
					g.ev_release[e] = (uint32_t)(md->v[5] * AUDIO_RATE / 1000);
				}
			}
		}
	}
	/* the group bus carrying a limiter (sound effects): events under it are mixed apart and limited */
	g.ev_lim = calloc((size_t)g.nev, 1);
	g.lim_ceiling = 1.0f;
	g.lim_env = 1.0f;
	uint32_t lim_bus = NONE;
	for (int b = 0; b < g.nbus && lim_bus == NONE; b++) {
		const SBus *bu = &g.bus[b];
		if (bu->kind != 0 || bu->parent == NONE || g.bus[bu->parent].parent != NONE)
			continue;   /* a group directly under the master only */
		for (uint32_t k = 0; k < bu->fxn; k++) {
			const SFx *fx = &g.fx[g.pool[bu->fxf + k]];
			if (fx->type == 11 && fx->pn >= 3 && !g.fx_off[g.pool[bu->fxf + k]]) {
				lim_bus = (uint32_t)b;
				g.lim_release = g.epar[fx->pf];
				g.lim_ceiling = db2lin(g.epar[fx->pf + 1]);
				g.lim_gain = db2lin(g.epar[fx->pf + 2]);
			}
		}
	}
	for (int e = 0; e < g.nev && lim_bus != NONE; e++) {
		uint32_t b = g.ev[e].ibus;
		for (int guard = 0; b != NONE && b < (uint32_t)g.nbus && guard < 16; guard++, b = g.bus[b].parent)
			if (b == lim_bus)
				g.ev_lim[e] = 1;
	}
	if (g.lim_release < 1)
		g.lim_release = 10;
	build_graphs();
	g.real_cap = REAL_MAX;
	if (getenv("PT_SOUND_REALCAP")) {   /* debug: a fixed number of decoded voices */
		g.real_cap = atoi(getenv("PT_SOUND_REALCAP"));
		g.real_cap = g.real_cap < 1 ? 1 : g.real_cap > MAX_VOICES ? MAX_VOICES : g.real_cap;
		g.fixed_cap = 1;
	}
	g.hash_n = 2048;
	g.hash = malloc(sizeof(int) * (size_t)g.hash_n);
	for (int i = 0; i < g.hash_n; i++)
		g.hash[i] = -1;
	for (int e = 0; e < g.nev; e++) {
		uint32_t h = hash_str(str_at(g.ev[e].path)) & (uint32_t)(g.hash_n - 1);
		while (g.hash[h] >= 0)
			h = (h + 1) & (uint32_t)(g.hash_n - 1);
		g.hash[h] = e;
	}
	for (int p = 0; p < g.nparm; p++) {
		g.gval[p] = g.gtgt[p] = g.parm[p].def;
		if (p < g.npseek && p < MAX_PARAMS && g.pseek[p] > 0)
			g.seekp[g.nseekp++] = (uint8_t)p;
	}
	g.f = f;
	g.trace = getenv("PT_SOUND_TRACE") != NULL;
	g.norand = getenv("PT_SOUND_NORAND") != NULL;   /* tests: random modulators off */
	g.nofx = getenv("PT_SOUND_NOFX") != NULL;       /* tests: effects off */
	g.ok = 1;
	return 1;
}

/* ------------------------------------------------------------------ sound data access */

static void load_resident(void)
{
	uint8_t *dst = g.res;
	uint32_t done = 0;
	while (done < g.res_bytes) {
		uint32_t n = g.res_bytes - done > (1u << 20) ? (1u << 20) : g.res_bytes - done;
		fseek(g.f, (long)(g.data_off + done), SEEK_SET);
		if (fread(dst + done, 1, n, g.f) != n)
			break;
		done += n;
	}
	mx_lock(&g.mx);
	g.res_ready = 1;
	mx_unlock(&g.mx);
}

static void stream_read_chunk(Stream *s, uint32_t c)
{
	const SWave *w = &g.wave[s->wave];
	uint32_t o = c * CHUNK, n = s->len - o > CHUNK ? CHUNK : s->len - o;
	fseek(g.f, (long)(g.data_off + w->off + o), SEEK_SET);
	if (fread(s->buf + o, 1, n, g.f) != n)
		memset(s->buf + o, 0, n);
#ifndef __vita__
	static int slow = -1;   /* tests: PT_SOUND_SLOWIO=KB/s, a memory card's speed */
	if (slow < 0)
		slow = getenv("PT_SOUND_SLOWIO") ? atoi(getenv("PT_SOUND_SLOWIO")) : 0;
	if (slow > 0)
		sleep_ms((int)(n / 1024 * 1000 / (uint32_t)slow));
#endif
}

static Stream *stream_get(uint32_t wave, uint32_t start_byte)
{
	Stream *s = NULL;
	for (int i = 0; i < MAX_STREAMS; i++)
		if (g.streams[i].used && g.streams[i].wave == (int)wave)
			s = &g.streams[i];
	if (!s) {
		const SWave *w = &g.wave[wave];
		/* make room: drop unused streams, least recently used first */
		for (;;) {
			int free_slot = -1, victim = -1;
			for (int i = 0; i < MAX_STREAMS; i++) {
				Stream *t = &g.streams[i];
				if (!t->used) {
					if (free_slot < 0)
						free_slot = i;
				} else if (!t->refs && !t->busy && t->pre_until <= g.tick &&
				           (victim < 0 || t->last_use < g.streams[victim].last_use))
					victim = i;
			}
			if (free_slot >= 0 && g.stream_bytes + w->len <= STREAM_BUDGET)
				break;
			if (victim < 0) {
				if (free_slot < 0)
					return NULL;
				break;   /* over budget but everything is in use: allow it */
			}
			Stream *t = &g.streams[victim];
			g.stream_bytes -= t->len;
			free(t->buf);
			free(t->loaded);
			memset(t, 0, sizeof *t);
		}
		for (int i = 0; i < MAX_STREAMS; i++)
			if (!g.streams[i].used) {
				s = &g.streams[i];
				break;
			}
		if (!s)
			return NULL;
		s->buf = malloc(w->len);
		s->nchunks = (w->len + CHUNK - 1) / CHUNK;
		s->loaded = calloc(s->nchunks, 1);
		if (!s->buf || !s->loaded) {
			free(s->buf);
			free(s->loaded);
			s->buf = NULL;
			s->loaded = NULL;
			return NULL;
		}
		s->used = 1;
		s->wave = (int)wave;
		s->len = w->len;
		s->nloaded = 0;
		g.stream_bytes += w->len;
	}
	s->refs++;
	s->last_use = g.tick;
	uint32_t c = start_byte / CHUNK;
	if (c < s->nchunks && !s->loaded[c])
		s->want = (int)c;
	return s;
}

/* Bytes [o, o+n) of a voice's sound, or NULL if not loaded yet. */
static const uint8_t *voice_bytes(Voice *v, uint32_t o, uint32_t n)
{
	const SWave *w = &g.wave[v->wave];
	if (o + n > w->len)
		return NULL;
	if (!v->st)
		return g.res + w->off + o;
	Stream *s = v->st;
	for (uint32_t c = o / CHUNK; c <= (o + n - 1) / CHUNK; c++)
		if (!s->loaded[c]) {
			if (g.offline) {
				stream_read_chunk(s, c);
				s->loaded[c] = 1;
				s->nloaded++;
				continue;
			}
			s->want = (int)c;
			return NULL;
		}
	return s->buf + o;
}

/* ------------------------------------------------------------------ decoding */

static VvDecoder *dec_get(int setup, int channels)
{
	int k = setup * 2 + channels - 1;
	if (g.nfree_dec[k] > 0)
		return g.free_dec[k][--g.nfree_dec[k]];
	return g.tmpl[setup][channels] ? vv_new(g.tmpl[setup][channels]) : NULL;
}

static void dec_put(VvDecoder *d, int setup, int channels)
{
	int k = setup * 2 + channels - 1;
	if (d && g.nfree_dec[k] < MAX_VOICES)
		g.free_dec[k][g.nfree_dec[k]++] = d;
	else
		vv_free(d);
}

static void voice_seek(Voice *v, uint32_t frame)
{
	const SWave *w = &g.wave[v->wave];
	const SSeek *s = g.seek + w->seek_first;
	int lo = 0, hi = (int)w->seek_n - 1;
	while (lo < hi) {   /* last seek point at or before frame */
		int mid = (lo + hi + 1) / 2;
		if (s[mid].gran <= frame)
			lo = mid;
		else
			hi = mid - 1;
	}
	v->rd = w->seek_n ? s[lo].off : 0;
	uint32_t gran = w->seek_n ? s[lo].gran : 0;
	v->skip = (int)(frame - gran);
	v->wpos = frame;
	v->pk_n = v->pk_i = 0;
	vv_reset(v->dec, v->rd == 0);
}

static float fifo_mem[MAX_VOICES][2][FIFO_N];

static uint32_t voice_frames(const Voice *v) { return v->bk ? v->bk->frames : g.wave[v->wave].frames; }
static int voice_chans(const Voice *v) { return v->bk ? v->bk->ch : (int)g.wave[v->wave].channels; }

static uint32_t fifo_count(const Voice *v) { return v->fw - v->fr; }

static void pcm_drop(PcmEnt *e)
{
	free(e->pcm);
	g.pcm_bytes -= e->frames * (uint32_t)e->ch * 2u;
	memset(e, 0, sizeof *e);
}

static int graph_node(EvGraph *gr, uint32_t b);
static int fx_params(uint32_t fi, const Inst *in, float rnd, float *out);
static void dec_fill(Voice *v, uint32_t want, int *waiting);

/* a bake runs on the loader thread, which shares its core with the texture page loader at the same
 * priority, and the Vita does not share a core between such threads: let it in every few ms */
static void bake_yield(uint64_t *t)
{
	if (g.offline)
		return;
	uint64_t now = now_us();
	if (now - *t > 3000) {
		sleep_ms(1);
		*t = now_us();
	}
}

static void bake_run(Bake *b)
{
	uint64_t ty = now_us();
	const EvGraph *gr = g.evg[b->ev];
	const SWave *w = &g.wave[b->wave];
	int path[GN], np = 0;
	for (int i = graph_node((EvGraph *)gr, b->bus); i >= 0 && np < GN; i = gr->parent[i])
		path[np++] = i;
	uint32_t len = b->len && b->len < w->frames ? b->len : w->frames;
	uint32_t total = len + BAKE_TAIL;
	float *L = calloc(total, sizeof(float)), *R = calloc(total, sizeof(float));
	float *f0 = malloc(sizeof(float) * FIFO_N), *f1 = malloc(sizeof(float) * FIFO_N);
	Voice v;
	memset(&v, 0, sizeof v);
	v.wave = b->wave;
	v.pcm_state = PCM_NONE;
	v.fq[0] = f0;
	v.fq[1] = f1;
	v.dec = g.tmpl[w->setup][w->channels] ? vv_new(g.tmpl[w->setup][w->channels]) : NULL;
	int ok = np > 0 && L && R && f0 && f1 && v.dec;
	uint32_t got = 0;
	if (ok) {
		/* decode it whole */
		voice_seek(&v, 0);
		while (got < len && !v.ended) {
			int waiting = 0;
			dec_fill(&v, FIFO_N, &waiting);
			uint32_t c = fifo_count(&v);
			if (!c || waiting)
				break;
			for (uint32_t k = 0; k < c && got < len; k++, got++) {
				uint32_t at = (v.fr + k) & (FIFO_N - 1);
				L[got] = f0[at];
				R[got] = f1[at];
			}
			v.fr = v.fw;
			bake_yield(&ty);
		}
		ok = got > 0;
	}
	if (v.dec)
		vv_free(v.dec);
	free(f0);
	free(f1);
	if (ok) {   /* what FMOD drops from the start (the play starts at s0) */
		uint32_t z = b->s0 + FMOD_START_DROP < got ? b->s0 + FMOD_START_DROP : got;
		memset(L, 0, sizeof(float) * z);
		memset(R, 0, sizeof(float) * z);
	}
	int cur = w->channels > 1 ? 2 : 1;
	uint32_t end = got;   /* frames that can be non-zero so far */
	for (int pi = 0; ok && pi < np; pi++) {
		int i = path[pi], ch = gr->chans[i];
		if (ch == 2 && cur == 1) {   /* mono into a stereo bus: centre, 3 dB down each side */
			for (uint32_t k = 0; k < end; k++) {
				L[k] *= 0.70710678f;
				R[k] = L[k];
			}
			cur = 2;
		}
		for (int k = 0; k < gr->nfx[i]; k++) {
			uint32_t fi = gr->fx[i][k];
			float pr[24];
			int npar = fx_params(fi, NULL, 0, pr);
			FxState *st = fx_new((int)g.fx[fi].type, pr, npar, AUDIO_RATE);
			if (!st)
				continue;
			uint32_t pos = 0;
			for (; pos < total; pos += BLOCK) {
				int n = total - pos > BLOCK ? BLOCK : (int)(total - pos);
				int silent = pos >= end;
				int t = fx_process(st, pr, npar, L + pos, R + pos, n, cur, silent);
				if (silent && !t)
					break;
				if (!(pos & 8191))
					bake_yield(&ty);
			}
			fx_free(st);
			if (pos > end)
				end = pos < total ? pos : total;
		}
	}
	/* trim the silence at the end of the tail (below -84 dB) */
	uint32_t frames = got;
	for (uint32_t k = end; ok && k > got; k--)
		if (fabsf(L[k - 1]) > 6e-5f || (cur == 2 && fabsf(R[k - 1]) > 6e-5f)) {
			frames = k;
			break;
		}
	uint32_t bytes = frames * (uint32_t)cur * 2u;
	int16_t *pcm = ok && g.bake_bytes + bytes <= BAKE_BUDGET ? malloc(bytes) : NULL;
	if (pcm) {
		for (uint32_t k = 0; k < frames; k++)
			for (int c = 0; c < cur; c++) {
				float x = (c ? R[k] : L[k]) * 32767.0f;
				pcm[k * (uint32_t)cur + (uint32_t)c] = (int16_t)(x > 32767.0f ? 32767 : x < -32768.0f ? -32768 : x);
			}
		b->pcm = pcm;
		b->frames = frames;
		b->ch = cur;
		g.bake_bytes += bytes;
		if (g.bake_dump[0]) {   /* tests: compare the console's bakes with the PC's */
			char fn[260];
			snprintf(fn, sizeof fn, "%s/bake_%u_%u_%u_%d.raw", g.bake_dump, b->ev, b->wave, b->s0, cur);
			FILE *f = fopen(fn, "wb");
			if (f) {
				fwrite(pcm, 1, bytes, f);
				fclose(f);
			}
		}
	}
	else if (ok)
		fprintf(stderr, "[sound] bake of %s (%u KB) does not fit the budget (%u of %u KB used): its effects play live\n",
		        str_at(g.ev[b->ev].path), bytes / 1024, g.bake_bytes / 1024, BAKE_BUDGET / 1024);
	free(L);
	free(R);
	__atomic_store_n(&b->state, pcm ? BAKE_READY : BAKE_FAILED, __ATOMIC_SEQ_CST);
}

static int bake_ready_n(void)
{
	int n = 0;
	for (int i = 0; i < g.nbake; i++)
		n += __atomic_load_n(&g.bake[i].state, __ATOMIC_SEQ_CST) == BAKE_READY;
	return n;
}

/* loader thread: makes one waiting bake; 0 if none */
static int bake_step(void)
{
	if (!g.bake || !g.res_ready)
		return 0;
	Bake *job = NULL;
	mx_lock(&g.mx);
	for (int i = 0; i < g.nbake && !job; i++)
		if (__atomic_load_n(&g.bake[i].state, __ATOMIC_SEQ_CST) == BAKE_QUEUED) {
			job = &g.bake[i];
			__atomic_store_n(&job->state, BAKE_RUNNING, __ATOMIC_SEQ_CST);
		}
	mx_unlock(&g.mx);
	if (!job)
		return 0;
	bake_run(job);
	return 1;
}

/* voice start (under the lock): play the baked sound if there is one, else ask for it */
static float det_roll(uint32_t fi);

/* the bake of a sound of an event (under the lock, or before the loader thread runs), queued if new */
static Bake *bake_get(uint32_t ev, uint32_t bus, uint32_t wave, uint32_t len, uint32_t s0)
{
	for (int i = 0; i < g.nbake; i++)
		if (g.bake[i].ev == ev && g.bake[i].bus == bus && g.bake[i].wave == wave && g.bake[i].s0 == s0)
			return &g.bake[i];
	if (g.nbake >= MAX_BAKES || g.bake_bytes >= BAKE_BUDGET) {
		static int told;
		if (!told++)
			fprintf(stderr, "[sound] bake budget full (%u KB): %s and later ones play their effects live\n",
			        BAKE_BUDGET / 1024, str_at(g.ev[ev].path));
		return NULL;
	}
	Bake *b = &g.bake[g.nbake];
	b->ev = ev;
	b->bus = bus;
	b->wave = wave;
	b->len = len;
	b->s0 = s0;
	__atomic_store_n(&b->state, BAKE_QUEUED, __ATOMIC_SEQ_CST);
	g.nbake++;
	return b;
}

static void bake_attach(Voice *v, const Inst *in, uint32_t bus, uint32_t len, uint32_t s0)
{
	if (!g.ev_bake || !g.ev_bake[in->ev] || g.nofx || bus == NONE)
		return;
	Bake *b = bake_get((uint32_t)in->ev, bus, v->wave, len, s0);
	if (!b)
		return;
	if (g.offline && __atomic_load_n(&b->state, __ATOMIC_SEQ_CST) == BAKE_QUEUED) {
		__atomic_store_n(&b->state, BAKE_RUNNING, __ATOMIC_SEQ_CST);
		bake_run(b);   /* tools: no loader thread */
	}
	if (__atomic_load_n(&b->state, __ATOMIC_SEQ_CST) == BAKE_READY) {
		v->bk = b;
		g.st_bake_plays++;
		/* the random pitch of the pitch shifters baked in: as the sound's rate */
		const EvGraph *gr = g.evg[in->ev];
		for (int i = graph_node((EvGraph *)gr, bus), guard = 0; i >= 0 && guard < GN; i = gr->parent[i], guard++)
			for (int k = 0; k < gr->nfx[i]; k++)
				if (g.fx[gr->fx[i][k]].type == FX_PITCHSHIFT)
					v->rand_st += det_roll(gr->fx[i][k]);
	}
}

/* first fill of a voice: read the sound from the cache, or keep what this play decodes */
static void pcm_attach(Voice *v)
{
	const SWave *w = &g.wave[v->wave];
	v->pcm_state = PCM_NONE;
	if (!g.pcm || v->st || !w->resident || w->frames == 0 || w->frames > PCM_MAX_FRAMES)
		return;
	PcmEnt *e = &g.pcm[v->wave];
	if (e->complete) {
		__atomic_add_fetch(&e->refs, 1, __ATOMIC_SEQ_CST);
		e->last = g.tick;
		v->pcm_state = PCM_READ;
		g.st_pcm_hits++;
		return;
	}
	g.st_pcm_misses++;
	if (v->wpos != 0 || v->skip != 0 || v->pk_n != 0)
		return;
	if (e->capturing) {
		/* a play that was cut short (collect, step: the next one stops it) kept the start:
		 * this one reads that and goes on keeping the rest */
		if (!__atomic_load_n(&e->abandoned, __ATOMIC_SEQ_CST))
			return;   /* another voice is keeping it right now */
		__atomic_store_n(&e->abandoned, 0, __ATOMIC_SEQ_CST);
		e->last = g.tick;
		v->pcm_state = e->filled ? PCM_PREFIX : PCM_CAPTURE;
		return;
	}
	uint32_t bytes = w->frames * w->channels * 2u;
	while (g.pcm_bytes + bytes > PCM_BUDGET) {   /* make room: the least recently used, unread */
		PcmEnt *old = NULL;
		for (int i = 0; i < g.nwave; i++) {
			PcmEnt *x = &g.pcm[i];
			int unused = x->complete ? __atomic_load_n(&x->refs, __ATOMIC_SEQ_CST) == 0
			                         : x->capturing && __atomic_load_n(&x->abandoned, __ATOMIC_SEQ_CST);
			if (unused && (!old || x->last < old->last))
				old = x;
		}
		if (!old)
			return;
		pcm_drop(old);
	}
	e->pcm = malloc(bytes);
	if (!e->pcm)
		return;
	g.pcm_bytes += bytes;
	e->frames = w->frames;
	e->ch = (int)w->channels;
	e->filled = 0;
	e->capturing = 1;
	e->last = g.tick;
	v->pcm_state = PCM_CAPTURE;
}

/* the capturing voice decoded k frames at its wpos */
static void pcm_capture(Voice *v, const float *a, const float *b, int k)
{
	PcmEnt *e = &g.pcm[v->wave];
	if (v->wpos != e->filled || e->filled + (uint32_t)k > e->frames) {   /* not in order: give up */
		pcm_drop(e);
		v->pcm_state = PCM_NONE;
		return;
	}
	int16_t *o = e->pcm + (size_t)e->filled * (size_t)e->ch;
	for (int i = 0; i < k; i++) {
		float x = a[i] * 32767.0f;
		o[0] = (int16_t)(x > 32767.0f ? 32767 : x < -32768.0f ? -32768 : x);
		if (e->ch > 1) {
			float y = b[i] * 32767.0f;
			o[1] = (int16_t)(y > 32767.0f ? 32767 : y < -32768.0f ? -32768 : y);
		}
		o += e->ch;
	}
	e->filled += (uint32_t)k;
	if (e->filled >= e->frames) {
		e->complete = 1;
		e->capturing = 0;
		v->pcm_state = PCM_NONE;   /* this voice goes on decoding; the next plays read */
	}
}

/* dec_fill for a voice reading the cache */
static void pcm_fill(Voice *v, uint32_t want)
{
	const PcmEnt *e = &g.pcm[v->wave];
	int guard = 0;
	const float sc = 1.0f / 32768.0f;
	while (fifo_count(v) < want && !v->ended) {
		if (v->pcm_state == PCM_PREFIX && v->wpos >= e->filled) {
			/* past what was kept: decode from here on, keeping it */
			voice_seek(v, e->filled);
			v->pcm_state = PCM_CAPTURE;
			return;
		}
		if (v->wpos >= e->frames) {
			if (v->loops != 0 && guard++ < 64) {
				if (v->loops > 0)
					v->loops--;
				v->wpos = 0;
				continue;
			}
			v->ended = 1;
			break;
		}
		uint32_t at = v->fw & (FIFO_N - 1);
		uint32_t k = FIFO_N - fifo_count(v);
		if (k > FIFO_N - at)
			k = FIFO_N - at;
		if (k > e->frames - v->wpos)
			k = e->frames - v->wpos;
		if (v->pcm_state == PCM_PREFIX && k > e->filled - v->wpos)
			k = e->filled - v->wpos;
		const int16_t *q = e->pcm + (size_t)v->wpos * (size_t)e->ch;
		float *L = v->fq[0] + at, *R = v->fq[1] + at;
		if (e->ch > 1)
			for (uint32_t i = 0; i < k; i++) {
				L[i] = (float)q[2 * i] * sc;
				R[i] = (float)q[2 * i + 1] * sc;
			}
		else
			for (uint32_t i = 0; i < k; i++)
				L[i] = R[i] = (float)q[i] * sc;
		v->fw += k;
		v->wpos += k;
	}
}

/* dec_fill for a voice playing a baked sound */
static void bake_fill(Voice *v, uint32_t want)
{
	const Bake *b = v->bk;
	const float sc = 1.0f / 32768.0f;
	while (fifo_count(v) < want && !v->ended) {
		if (v->wpos >= b->frames) {
			v->ended = 1;
			break;
		}
		uint32_t at = v->fw & (FIFO_N - 1);
		uint32_t k = FIFO_N - fifo_count(v);
		if (k > FIFO_N - at)
			k = FIFO_N - at;
		if (k > b->frames - v->wpos)
			k = b->frames - v->wpos;
		const int16_t *q = b->pcm + (size_t)v->wpos * (size_t)b->ch;
		float *L = v->fq[0] + at, *R = v->fq[1] + at;
		if (b->ch > 1)
			for (uint32_t i = 0; i < k; i++) {
				L[i] = (float)q[2 * i] * sc;
				R[i] = (float)q[2 * i + 1] * sc;
			}
		else
			for (uint32_t i = 0; i < k; i++)
				L[i] = R[i] = (float)q[i] * sc;
		v->fw += k;
		v->wpos += k;
	}
}

/* Decodes until the voice has `want` frames buffered (or the ring is full). Stops short at the end
 * of the sound or when its data is not loaded yet (then *waiting is set). Only the mixer thread
 * decodes. */
static void dec_fill(Voice *v, uint32_t want, int *waiting)
{
	const SWave *w = &g.wave[v->wave];
	int guard = 0;
	if (want > FIFO_N)
		want = FIFO_N;
	if (v->bk) {
		bake_fill(v, want);
		return;
	}
	if (!v->pcm_state)
		pcm_attach(v);
	if (v->pcm_state == PCM_READ || v->pcm_state == PCM_PREFIX) {
		pcm_fill(v, want);
		if (v->pcm_state != PCM_CAPTURE)
			return;
	}
	while (fifo_count(v) < want && !v->ended) {
		int n = (int)(FIFO_N - fifo_count(v)), got = 0;
		if (v->pk_i < v->pk_n) {
			int k = v->pk_n - v->pk_i;
			if (v->skip > 0) {
				int s = k < v->skip ? k : v->skip;
				v->skip -= s;
				v->pk_i += s;
				continue;
			}
			if (k > n - got)
				k = n - got;
			if (v->wpos + (uint32_t)k > w->frames)
				k = (int)(w->frames - v->wpos);
			if (k <= 0) {
				v->pk_n = v->pk_i = 0;
				continue;
			}
			if (v->pcm_state == PCM_CAPTURE)
				pcm_capture(v, v->pk[0] + v->pk_i, v->pk[1] + v->pk_i, k);
			uint32_t at = v->fw & (FIFO_N - 1);
			int k1 = (int)(FIFO_N - at) < k ? (int)(FIFO_N - at) : k;
			memcpy(v->fq[0] + at, v->pk[0] + v->pk_i, sizeof(float) * (size_t)k1);
			memcpy(v->fq[1] + at, v->pk[1] + v->pk_i, sizeof(float) * (size_t)k1);
			if (k > k1) {
				memcpy(v->fq[0], v->pk[0] + v->pk_i + k1, sizeof(float) * (size_t)(k - k1));
				memcpy(v->fq[1], v->pk[1] + v->pk_i + k1, sizeof(float) * (size_t)(k - k1));
			}
			v->fw += (uint32_t)k;
			v->pk_i += k;
			v->wpos += (uint32_t)k;
			got += k;
			continue;
		}
		if (v->wpos >= w->frames || v->rd + 2 > w->len) {
			if (v->loops != 0 && w->frames > 0 && guard++ < 64) {
				if (v->loops > 0)
					v->loops--;
				voice_seek(v, 0);
				continue;
			}
			v->ended = 1;
			break;
		}
		const uint8_t *p = voice_bytes(v, v->rd, 2);
		if (!p) {
			*waiting = 1;
			break;
		}
		uint32_t len = (uint32_t)p[0] | (uint32_t)p[1] << 8;
		if (!len) {
			v->rd = w->len;
			continue;
		}
		p = voice_bytes(v, v->rd + 2, len);
		if (!p) {
			*waiting = 1;
			break;
		}
		float *out[2];
		int m = vv_decode(v->dec, p, (int)len, out);
		v->rd += 2 + len;
		if (m <= 0) {
			v->pk_n = v->pk_i = 0;
			continue;
		}
		v->pk[0] = out[0];
		v->pk[1] = w->channels > 1 ? out[1] : out[0];
		v->pk_n = m;
		v->pk_i = 0;
	}
}

/* Up to n frames of the sound into L/R, from the ring (decoding now if the fill ahead fell
 * short). Stops short at the end of the sound or when its data is not loaded yet. */
static int dec_pull(Voice *v, float *L, float *R, int n, int *waiting)
{
	if (fifo_count(v) < (uint32_t)n)
		dec_fill(v, (uint32_t)n, waiting);
	int got = (int)fifo_count(v);
	if (got > n)
		got = n;
	uint32_t at = v->fr & (FIFO_N - 1);
	int k1 = (int)(FIFO_N - at) < got ? (int)(FIFO_N - at) : got;
	memcpy(L, v->fq[0] + at, sizeof(float) * (size_t)k1);
	memcpy(R, v->fq[1] + at, sizeof(float) * (size_t)k1);
	if (got > k1) {
		memcpy(L + k1, v->fq[0], sizeof(float) * (size_t)(got - k1));
		memcpy(R + k1, v->fq[1], sizeof(float) * (size_t)(got - k1));
	}
	v->fr += (uint32_t)got;
	return got;
}

/* n output frames (pitch applied) into L/R; silence past the end. Returns 0 once finished. */
static int voice_render(Voice *v, float *L, float *R, int n)
{
	int i = 0;
	int waiting = 0;
	if (v->virt) {
		uint32_t wf = voice_frames(v);
		v->mute = v->mute > (uint32_t)n ? v->mute - (uint32_t)n : 0;
		memset(L, 0, sizeof(float) * (size_t)n);
		memset(R, 0, sizeof(float) * (size_t)n);
		v->vpos += (double)n * v->rate;
		if (v->vpos >= (double)wf) {
			if (v->loops == 0 || !wf)
				return 0;
			if (v->loops > 0)
				v->loops--;
			v->vpos -= (double)wf * (double)(uint64_t)(v->vpos / (double)wf);
		}
		return 1;
	}
	if (v->rate == 1.0 && v->in_n == 0) {
		i = dec_pull(v, L, R, n, &waiting);
	} else {
		while (i < n) {
			int ip = (int)v->in_pos;
			if (ip + 1 >= v->in_n) {
				/* keep the frame we interpolate from, read more */
				int keep = v->in_n - ip;
				if (keep < 0)
					keep = 0;
				if (keep > 0) {
					memmove(v->in[0], v->in[0] + ip, sizeof(float) * (size_t)keep);
					memmove(v->in[1], v->in[1] + ip, sizeof(float) * (size_t)keep);
				}
				v->in_pos -= ip;
				v->in_n = keep;
				int need = (int)((double)(n - i) * v->rate) + 2;
				if (need > RS_CAP - keep)
					need = RS_CAP - keep;
				int got = v->ended && !fifo_count(v) ? 0 : dec_pull(v, v->in[0] + keep, v->in[1] + keep, need, &waiting);
				v->in_n += got;
				if (got == 0) {
					if (v->in_n == 1 && v->ended) {   /* last frame */
						L[i] = v->in[0][0];
						R[i] = v->in[1][0];
						i++;
						v->in_n = 0;
					}
					break;
				}
				continue;
			}
			float fr = (float)(v->in_pos - ip);
			L[i] = v->in[0][ip] + (v->in[0][ip + 1] - v->in[0][ip]) * fr;
			R[i] = v->in[1][ip] + (v->in[1][ip + 1] - v->in[1][ip]) * fr;
			v->in_pos += v->rate;
			i++;
		}
	}
	if (i < n) {
		memset(L + i, 0, sizeof(float) * (size_t)(n - i));
		memset(R + i, 0, sizeof(float) * (size_t)(n - i));
		if (waiting) {
			/* data still loading: keep time, drop what we could not play */
			uint32_t miss = (uint32_t)((n - i) * v->rate + 0.5);
			v->skip += (int)miss;
			v->wpos += miss;
			/* far behind: go there by the seek table once the data is in, rather than decode
			 * everything missed in one go */
			if (v->skip > 8192 && !v->bk && v->wpos < g.wave[v->wave].frames)
				voice_seek(v, v->wpos);
		}
	}
	if (v->mute) {
		uint32_t z = v->mute < (uint32_t)n ? v->mute : (uint32_t)n;
		memset(L, 0, sizeof(float) * z);
		memset(R, 0, sizeof(float) * z);
		v->mute -= z;
	}
	return !(v->ended && v->in_n == 0 && !fifo_count(v)) || waiting;
}

/* Sound frame the listener is hearing now (decoded but not yet played frames taken off). */
static double voice_heard_pos(const Voice *v)
{
	double p = (double)v->wpos - (double)fifo_count(v) - (double)v->skip;
	if (v->in_n > 0)
		p -= (double)v->in_n - v->in_pos;
	return p < 0 ? 0 : p;
}

static void voice_go_virtual(Voice *v)
{
	v->vpos = voice_heard_pos(v);
	v->virt = 1;
	v->fr = v->fw = 0;
	v->in_n = 0;
	v->in_pos = 0;
}

static void voice_wake(Voice *v)
{
	uint32_t wf = voice_frames(v);
	v->virt = 0;
	uint32_t at = (uint32_t)v->vpos;
	if (at >= wf)
		at = wf ? wf - 1 : 0;
	v->ended = 0;
	v->fr = v->fw = 0;
	v->in_n = 0;
	v->in_pos = 0;
	voice_seek(v, at);
}

static void voice_free(Voice *v)
{
	if (v->busy) {   /* the mixer is filling it right now: it frees it when done */
		v->dead = 1;
		v->inst = -1;
		v->place = -2;
		return;
	}
	if (v->dec)
		dec_put(v->dec, v->dec_setup, (int)g.wave[v->wave].channels);
	if (v->pcm_state == PCM_READ)
		__atomic_sub_fetch(&g.pcm[v->wave].refs, 1, __ATOMIC_SEQ_CST);
	else if (v->pcm_state == PCM_CAPTURE || v->pcm_state == PCM_PREFIX)
		__atomic_store_n(&g.pcm[v->wave].abandoned, 1, __ATOMIC_SEQ_CST);
	if (v->st) {
		v->st->refs--;
		v->st->last_use = g.tick;
	}
	memset(v, 0, sizeof *v);
}

/* ------------------------------------------------------------------ parameters, automation */

static float param_value(const Inst *in, uint32_t p)
{
	if (p >= (uint32_t)g.nparm)
		return 0;
	return (g.parm[p].flags & PARAM_GLOBAL) || !in ? g.gval[p] : in->pv[p];
}

static float curve_eval(uint32_t c, float x)
{
	const SCurve *cv = &g.curve[c];
	const SCpt *p = g.cpt + cv->first;
	if (!cv->n)
		return 0;
	if (x <= p[0].x)
		return p[0].y;
	for (uint32_t i = 1; i < cv->n; i++)
		if (x < p[i].x) {
			float t = (x - p[i - 1].x) / (p[i].x - p[i - 1].x);
			return p[i - 1].y + (p[i].y - p[i - 1].y) * t;
		}
	return p[cv->n - 1].y;
}

static float map_eval(uint32_t m, float x)
{
	if (m == NONE)
		return x;
	const SMap *mp = &g.map[m];
	const SMpt *p = g.mpt + mp->first;
	if (!mp->n)
		return x;
	if (x <= p[0].x)
		return p[0].y;
	for (uint32_t i = 1; i < mp->n; i++)
		if (x < p[i].x) {
			float t = (x - p[i - 1].x) / (p[i].x - p[i - 1].x);
			return p[i - 1].y + (p[i].y - p[i - 1].y) * t;
		}
	return p[mp->n - 1].y;
}

/* Value of property `id` on an object: the base value, or (when automated) the sum (volume,
 * pitch) or product (fade) of its automation curves. */
static float prop_value(uint32_t pf, uint32_t pn, uint32_t id, float base, const Inst *in)
{
	for (uint32_t k = 0; k < pn; k++) {
		const SProp *pr = &g.prop[pf + k];
		if (pr->id != id || !pr->an)
			continue;
		float acc = id == PROP_FADE ? 1.0f : 0.0f;
		for (uint32_t a = 0; a < pr->an; a++) {
			const SAuto *au = &g.autom[g.pool[pr->af + a]];
			float x = au->src == NONE ? (in ? (float)in->pos : 0.0f) : param_value(in, au->src);
			float y = map_eval(pr->map, curve_eval(au->curve, x));
			if (id == PROP_FADE)
				acc *= y;
			else
				acc += y;
		}
		return acc;
	}
	return base;
}

static float bus_db(uint32_t b, const Inst *in)
{
	const SBus *bu = &g.bus[b];
	return prop_value(bu->pf, bu->pn, PROP_VOLUME, bu->volume, in);
}

/* gain of the chain from bus b up to its root */
static float chain_db(uint32_t b, const Inst *in, uint32_t *saw_root)
{
	float db = 0;
	int guard = 0;
	while (b != NONE && b < (uint32_t)g.nbus && guard++ < 16) {
		db += bus_db(b, in);
		if (saw_root)
			*saw_root = b;
		b = g.bus[b].parent;
	}
	return db;
}


/* ------------------------------------------------------------------ effect graphs */

static int graph_node(EvGraph *gr, uint32_t b)
{
	for (int i = 0; i < gr->n; i++)
		if (gr->bus[i] == b)
			return i;
	return -1;
}

/* adds the chain from bus b up to the event's top bus; chans: of the sound entering at b */
static int graph_add_chain(EvGraph *gr, uint32_t b, int chans)
{
	int prev = -1;
	for (int guard = 0; b != NONE && b < (uint32_t)g.nbus && guard < 16; guard++, b = g.bus[b].parent) {
		int i = graph_node(gr, b);
		if (i < 0) {
			if (gr->n >= GN)
				return 0;
			i = gr->n++;
			gr->bus[i] = b;
			gr->parent[i] = -1;
			gr->chans[i] = 1;
		}
		if (chans > gr->chans[i])
			gr->chans[i] = chans;
		if (prev >= 0)
			gr->parent[prev] = i;
		prev = i;
	}
	return 1;
}

static int graph_add_inst(EvGraph *gr, uint32_t placed)
{
	const SInst *ps = &g.inst[placed];
	uint32_t ents[64];
	int ne = 0;
	if (ps->kind == 1)
		for (uint32_t k = 0; k < ps->ln && ne < 64; k++)
			ents[ne++] = g.pool[ps->lf + 2 * k];
	else
		ents[ne++] = placed;
	for (int k = 0; k < ne; k++) {
		if (ents[k] >= (uint32_t)g.ninst)
			continue;
		const SInst *si = &g.inst[ents[k]];
		uint32_t bus = si->bus != NONE ? si->bus : ps->bus;
		int ch = si->kind == 0 && si->ref < (uint32_t)g.nwave && g.wave[si->ref].channels > 1 ? 2 : 1;
		if (bus != NONE && !graph_add_chain(gr, bus, ch))
			return 0;
	}
	return 1;
}

/* a pitch shifter at pitch 1, not automated, with a random modulator: detune only. 0 = no,
 * 1 = detune, 2 = does nothing (pitch 1, nothing moves it) */
static int fx_detune_only(uint32_t fi)
{
	const SFx *x = &g.fx[fi];
	if (x->type != FX_PITCHSHIFT || x->pn < 1 || g.epar[x->pf] != 1.0f || getenv("PT_SOUND_VOCODER"))
		return 0;   /* (PT_SOUND_VOCODER: tests, the FFT pitch shifter for these too) */
	int rnd = 0;
	for (uint32_t j = 0; j < x->propn; j++) {
		const SProp *pr = &g.prop[x->propf + j];
		if (pr->id != 1000)
			continue;
		if (pr->an)
			return 0;
		for (uint32_t m = 0; m < pr->mn; m++)
			if (g.mod[g.pool[pr->mf + m]].kind == 1)
				rnd = 1;
			else
				return 0;
	}
	return rnd ? 1 : 2;
}

static float det_roll(uint32_t fi)
{
	const SFx *x = &g.fx[fi];
	float st = 0;
	for (uint32_t j = 0; j < x->propn && !g.norand; j++) {
		const SProp *pr = &g.prop[x->propf + j];
		if (pr->id != 1000)
			continue;
		for (uint32_t m = 0; m < pr->mn; m++) {
			const SMod *md = &g.mod[g.pool[pr->mf + m]];
			if (md->kind == 1)
				st += (rndf() - 0.5f) * md->amount * FX_RANDOM_PITCH_SCALE;
		}
	}
	return st;
}

/* semitones of detune for a voice entering at bus b; *db: the level to add (0 if not detuned) */
static float inst_detune(const Inst *in, uint32_t b, float *db)
{
	const EvDetune *d = g.evdet[in->ev];
	*db = 0;
	if (!d)
		return 0;
	float st = 0;
	for (int guard = 0; b != NONE && b < (uint32_t)g.nbus && guard < 16; guard++, b = g.bus[b].parent)
		for (int k = 0; k < d->n; k++)
			if (d->bus[k] == b) {
				st += in->det_st[k];
				*db = d->db;
			}
	return st;
}

/* can this event's effects be baked: every effect fixed and of a kind that works on one sound
 * at a time (no limiter, no distortion: they depend on level), none after the panner, and every
 * sound a short one kept in memory that does not loop */
static int bake_inst_ok(uint32_t ii)
{
	if (ii >= (uint32_t)g.ninst)
		return 0;
	const SInst *si = &g.inst[ii];
	if (si->kind != 0 || si->ref >= (uint32_t)g.nwave || si->loops != 0)
		return 0;
	const SWave *w = &g.wave[si->ref];
	return w->resident && w->frames > 0 && w->frames <= BAKE_MAX_FRAMES;
}

static int bake_ok(const EvGraph *gr, int e);
static Bake *bake_get(uint32_t ev, uint32_t bus, uint32_t wave, uint32_t len, uint32_t s0);

/* Queues a bake of every sound that starts an event with bakeable effects, so the loader thread
 * makes them in the background before they are played (a first play otherwise ran the effects
 * live: kashingcombo took 30% of the core and the game waited 300 ms on the mixer in 5 s).
 * FFT pitch shifters and reverbs first; what does not fit the budget bakes on its first play. */
static void bake_queue_all(void)
{
	if (!g.ev_bake || !g.bake)
		return;
	for (int pass = 0; pass < 2; pass++)
		for (int e = 0; e < g.nev; e++) {
			if (!g.ev_bake[e] || !g.evg[e])
				continue;
			const EvGraph *gr = g.evg[e];
			int costly = 0;
			for (int i = 0; i < gr->n; i++)
				for (int k = 0; k < gr->nfx[i]; k++) {
					uint32_t t = g.fx[gr->fx[i][k]].type;
					costly |= t == FX_PITCHSHIFT || t == FX_SFXREVERB;
				}
			if (costly != (pass == 0))
				continue;
			const STl *tl = &g.tl[g.ev[e].tl];
			for (uint32_t k = 0; k < tl->pn; k++) {
				const SPlace *pl = &g.place[tl->pf + k];
				if (pl->start != 0 || pl->inst >= (uint32_t)g.ninst)
					continue;
				const SInst *ps = &g.inst[pl->inst];
				uint32_t n = ps->kind == 1 ? ps->ln : 1;
				for (uint32_t j = 0; j < n; j++) {
					uint32_t ii = ps->kind == 1 ? g.pool[ps->lf + 2 * j] : pl->inst;
					if (ii >= (uint32_t)g.ninst)
						continue;
					const SInst *si = &g.inst[ii];
					if (si->kind != 0 || si->ref >= (uint32_t)g.nwave)
						continue;
					uint32_t bus = si->bus != NONE ? si->bus : ps->bus;
					uint32_t s0 = ps->start + (ii != pl->inst ? si->start : 0);
					if (bus != NONE)
						bake_get((uint32_t)e, bus, si->ref, pl->len + s0, s0);
				}
			}
		}
}

static int bake_ok(const EvGraph *gr, int e)
{
	const STl *tl = &g.tl[g.ev[e].tl];
	for (uint32_t k = 0; k < tl->pn; k++) {
		uint32_t ii = g.place[tl->pf + k].inst;
		const SInst *ps = &g.inst[ii];
		if (ps->kind == 1) {
			if (ps->loops != 0 || !ps->ln)
				return 0;
			for (uint32_t j = 0; j < ps->ln; j++)
				if (!bake_inst_ok(g.pool[ps->lf + 2 * j]))
					return 0;
		} else if (!bake_inst_ok(ii))
			return 0;
	}
	for (int i = 0; i < gr->n; i++) {
		if (gr->parent[i] < 0 && gr->prepan[i] >= 0 && gr->nfx[i] > gr->prepan[i])
			return 0;   /* effects after the panner */
		for (int k = 0; k < gr->nfx[i]; k++) {
			const SFx *x = &g.fx[gr->fx[i][k]];
			int t = (int)x->type;
			if (t != FX_ECHO && t != FX_FLANGE && t != FX_PITCHSHIFT && t != FX_CHORUS && t != FX_SFXREVERB &&
			    t != FX_THREE_EQ && t != FX_MULTIBAND_EQ)
				return 0;
			for (uint32_t j = 0; j < x->propn; j++) {
				const SProp *pr = &g.prop[x->propf + j];
				if (pr->id < 1000)
					continue;
				if (pr->an)
					return 0;   /* automated */
				for (uint32_t m = 0; m < pr->mn; m++)   /* a random pitch on a pitch shifter becomes the
				                                          * sound's rate (bake_attach); other modulation, no */
					if (t != FX_PITCHSHIFT || pr->id != 1000 || g.mod[g.pool[pr->mf + m]].kind != 1)
						return 0;
			}
		}
	}
	return 1;
}

static void build_graphs(void)
{
	g.evg = calloc((size_t)g.nev, sizeof(EvGraph *));
	g.evdet = calloc((size_t)g.nev, sizeof(EvDetune *));
	g.st_ev_us = calloc((size_t)g.nev, sizeof(uint32_t));
	if (!getenv("PT_SOUND_NOPCM"))   /* (env: compare with decoding every play) */
		g.pcm = calloc((size_t)g.nwave, sizeof(PcmEnt));
	g.pcm_budget = getenv("PT_SOUND_PCM_KB") ? (uint32_t)atoi(getenv("PT_SOUND_PCM_KB")) * 1024u : 6u << 20;
	if (!getenv("PT_SOUND_NOBAKE")) {   /* (env: compare with the live effects) */
		g.ev_bake = calloc((size_t)g.nev, 1);
		g.bake = calloc(MAX_BAKES, sizeof(Bake));
		/* all the game's bakes take 25.6 MB; at 24 MB the last one queued, ratsniff, never fitted
		 * and every rat block ran its EQ live (Pillar John's room: the mixer at 99%, cracking) */
		g.bake_budget = (getenv("PT_SOUND_BAKE_MB") ? (uint32_t)atoi(getenv("PT_SOUND_BAKE_MB")) : 32u) << 20;
	}
	g.ev_drop = calloc((size_t)g.nev, 1);
	int with = 0;
	for (int e = 0; e < g.nev; e++) {
		EvGraph gr;
		memset(&gr, 0, sizeof gr);
		const STl *tl = &g.tl[g.ev[e].tl];
		int ok = 1;
		for (uint32_t k = 0; k < tl->pn && ok; k++)
			ok = graph_add_inst(&gr, g.place[tl->pf + k].inst);
		if (!ok || !gr.n)
			continue;
		int any = 0;
		EvDetune det;
		memset(&det, 0, sizeof det);
		for (int i = 0; i < gr.n; i++) {
			const SBus *bu = &g.bus[gr.bus[i]];
			gr.prepan[i] = -1;
			for (uint32_t k = 0; k < bu->fxn && gr.nfx[i] < GFX; k++) {
				uint32_t fi = g.pool[bu->fxf + k];
				if (fi >= (uint32_t)g.nfx)
					continue;
				if (g.fx[fi].type == FX_PAN && gr.prepan[i] < 0)
					gr.prepan[i] = gr.nfx[i];   /* effects from here on work on the panned (stereo) sound */
				if (g.fx[fi].type != FX_PAN && g.ev_drop)
					g.ev_drop[e] = 1;
				if (g.fx_off[fi] || !fx_supported((int)g.fx[fi].type))
					continue;
				int dt = fx_detune_only(fi);
				if (dt == 1 && det.n < NDET) {
					det.bus[det.n] = gr.bus[i];
					det.fx[det.n++] = fi;
					continue;
				}
				if (dt == 2)
					continue;
				gr.fx[i][gr.nfx[i]++] = fi;
			}
			any |= gr.nfx[i] > 0;
		}
		if (det.n) {
			for (int k = 0; k < g.ndgan && !getenv("PT_SOUND_NODGAN"); k++)   /* (env: measuring it) */
				if (g.dgan[k].ev == (uint32_t)e)
					det.db = g.dgan[k].db;
			EvDetune *dc = malloc(sizeof det);
			if (dc) {
				*dc = det;
				g.evdet[e] = dc;
			}
		}
		if (!any)
			continue;
		/* a parent carries at least its children's channels; order by depth, deepest first */
		int depth[GN];
		for (int i = 0; i < gr.n; i++) {
			depth[i] = 0;
			for (int j = gr.parent[i], guard = 0; j >= 0 && guard < GN; j = gr.parent[j], guard++)
				depth[i]++;
		}
		for (int pass = 0; pass < GN; pass++)
			for (int i = 0; i < gr.n; i++)
				if (gr.parent[i] >= 0 && gr.chans[gr.parent[i]] < gr.chans[i])
					gr.chans[gr.parent[i]] = gr.chans[i];
		int no = 0;
		for (int d = GN; d >= 0; d--)
			for (int i = 0; i < gr.n; i++)
				if (depth[i] == d)
					gr.order[no++] = i;
		EvGraph *copy = malloc(sizeof gr);
		if (copy) {
			*copy = gr;
			g.evg[e] = copy;
			with++;
			if (g.ev_bake && bake_ok(copy, e))
				g.ev_bake[e] = 1;
		}
	}
	(void)with;
	bake_queue_all();
}

/* current parameters of effect fi on an instance: automation, then the instance's random roll */
static int fx_params(uint32_t fi, const Inst *in, float rnd, float *out)
{
	const SFx *x = &g.fx[fi];
	int np = (int)(x->pn < 24 ? x->pn : 24);
	for (int k = 0; k < np; k++)
		out[k] = g.epar[x->pf + (uint32_t)k];
	for (uint32_t k = 0; k < x->propn; k++) {
		const SProp *pr = &g.prop[x->propf + k];
		if (pr->id < 1000 || pr->id - 1000 >= (uint32_t)np || !pr->an)
			continue;
		out[pr->id - 1000] = prop_value(x->propf, x->propn, pr->id, out[pr->id - 1000], in);
	}
	if (x->type == FX_PITCHSHIFT && rnd != 0 && np > 0)
		out[0] *= powf(2.0f, rnd / 12.0f);
	return np;
}

static void fx_roll(Inst *in)
{
	const EvGraph *gr = g.evg[in->ev];
	for (int i = 0; i < gr->n; i++)
		for (int k = 0; k < gr->nfx[i]; k++) {
			const SFx *x = &g.fx[gr->fx[i][k]];
			float st = 0;
			for (uint32_t j = 0; j < x->propn && !g.norand; j++) {
				const SProp *pr = &g.prop[x->propf + j];
				if (pr->id != 1000 || x->type != FX_PITCHSHIFT)
					continue;
				for (uint32_t m = 0; m < pr->mn; m++) {
					const SMod *md = &g.mod[g.pool[pr->mf + m]];
					if (md->kind == 1)
						st += (rndf() - 0.5f) * md->amount * FX_RANDOM_PITCH_SCALE;
				}
			}
			in->fx->rnd[i][k] = st;
		}
}

static InstFx *inst_fx(Inst *in)
{
	if (in->fx)
		return in->fx;
	const EvGraph *gr = g.evg[in->ev];
	InstFx *F = calloc(1, sizeof *F);
	if (!F)
		return NULL;
	in->fx = F;
	fx_roll(in);
	for (int i = 0; i < gr->n; i++) {
		F->gprev[i] = -1;
		for (int k = 0; k < gr->nfx[i]; k++) {
			float p[24];
			int np = fx_params(gr->fx[i][k], in, F->rnd[i][k], p);
			F->st[i][k] = fx_new((int)g.fx[gr->fx[i][k]].type, p, np, AUDIO_RATE);
		}
	}
	return F;
}

static void inst_fx_free(Inst *in)
{
	if (!in->fx)
		return;
	for (int i = 0; i < GN; i++)
		for (int k = 0; k < GFX; k++)
			fx_free(in->fx->st[i][k]);
	free(in->fx);
	in->fx = NULL;
}

/* ------------------------------------------------------------------ instances */

static Inst *inst_get(uint32_t h)
{
	uint32_t slot = (h & 0xFFF) - 1;   /* handle: slot + 1 | generation << 12 */
	if (!h || slot >= MAX_INST)
		return NULL;
	Inst *in = &g.in[slot];
	if (in->state == ST_FREE || in->gen != (h >> 12))
		return NULL;
	return in;
}

static void inst_kill_voices(int slot)
{
	for (int i = 0; i < MAX_VOICES; i++)
		if (g.voice[i].active && g.voice[i].inst == slot)
			voice_free(&g.voice[i]);
}

static void inst_free(int slot)
{
	inst_kill_voices(slot);
	Inst *in = &g.in[slot];
	inst_fx_free(in);
	uint32_t gen = in->gen + 1;
	memset(in, 0, sizeof *in);
	in->gen = gen & 0xFFFFF;
	in->state = ST_FREE;
}

/* Pick what a placed instrument plays: itself, or one entry of a multi instrument. */
static uint32_t inst_pick(uint32_t ii)
{
	const SInst *si = &g.inst[ii];
	if (si->kind != 1 || !si->ln)
		return ii;
	float total = 0;
	for (uint32_t k = 0; k < si->ln; k++) {
		float wgt;
		memcpy(&wgt, &g.pool[si->lf + 2 * k + 1], 4);
		total += wgt;
	}
	float r = rndf() * total;
	for (uint32_t k = 0; k < si->ln; k++) {
		float wgt;
		memcpy(&wgt, &g.pool[si->lf + 2 * k + 1], 4);
		if (r < wgt)
			return g.pool[si->lf + 2 * k];
		r -= wgt;
	}
	return g.pool[si->lf + 2 * (si->ln - 1)];
}

static float inst_random_pitch(uint32_t ii)
{
	if (g.norand)
		return 0;
	const SInst *si = &g.inst[ii];
	float st = 0;
	for (uint32_t k = 0; k < si->pn; k++) {
		const SProp *pr = &g.prop[si->pf + k];
		if (pr->id != PROP_PITCH)
			continue;
		for (uint32_t m = 0; m < pr->mn; m++) {
			const SMod *md = &g.mod[g.pool[pr->mf + m]];
			if (md->kind == 1)   /* random: amount spread around the base value */
				st += (rndf() - 0.5f) * md->amount * AUDIO_RANDOM_PITCH_SCALE;
		}
	}
	return st;
}

/* Starts placement p of instance `slot` at timeline position pos. */
static float tfad_gain(uint32_t c, float x);
static uint32_t tfad_find(uint32_t t, uint32_t bus, uint32_t dir);

static void place_start(int slot, uint32_t p, uint32_t pos, float xf, float xf_step)
{
	Inst *in = &g.in[slot];
	const SPlace *pl = &g.place[p];
	uint32_t ii = inst_pick(pl->inst);
	const SInst *si = &g.inst[ii];
	if (si->kind != 0 || si->ref == NONE || si->ref >= (uint32_t)g.nwave)
		return;   /* silence, nested events (not supported yet) */
	const SWave *w = &g.wave[si->ref];
	uint32_t off = pos - pl->start + g.inst[pl->inst].start + (ii != pl->inst ? si->start : 0);
	int loops = si->loops;
	if (off >= w->frames) {
		if (loops == 0 || !w->frames)
			return;
		off %= w->frames;
	}
	if (w->resident && !g.res_ready)
		return;
	Voice *v = NULL;
	for (int i = 0; i < MAX_VOICES; i++)
		if (!g.voice[i].active) {
			v = &g.voice[i];
			break;
		}
	if (!v) {
		/* steal the quietest-looking: a detached (fading) voice first, else the oldest one-shot */
		for (int i = 0; i < MAX_VOICES && !v; i++)
			if (g.voice[i].place < 0)
				v = &g.voice[i];
		if (!v)
			return;
		voice_free(v);
	}
	v->dec = dec_get((int)w->setup, (int)w->channels);
	if (!v->dec)
		return;
	v->dec_setup = (int)w->setup;
	v->active = 1;
	v->fq[0] = fifo_mem[v - g.voice][0];
	v->fq[1] = fifo_mem[v - g.voice][1];
	v->fr = v->fw = 0;
	v->inst = slot;
	v->place = (int)p;
	v->sub = (int)ii;
	v->wave = si->ref;
	v->loops = loops;
	v->st = NULL;
	if (!w->resident) {
		uint32_t gran_byte = 0;
		const SSeek *s = g.seek + w->seek_first;
		for (uint32_t k = 0; k < w->seek_n && s[k].gran <= off; k++)
			gran_byte = s[k].off;
		v->st = stream_get(si->ref, gran_byte);
		if (!v->st) {
			dec_put(v->dec, v->dec_setup, (int)w->channels);
			memset(v, 0, sizeof *v);
			return;
		}
	}
	v->rand_st = inst_random_pitch(ii) + (ii != pl->inst ? inst_random_pitch(pl->inst) : 0);
	v->rate = 1.0;
	v->in_n = 0;
	v->in_pos = 0;
	v->xf = xf;
	v->xf_step = xf_step;
	v->xtrack = g.inst[pl->inst].bus;
	v->xfc1 = 0;
	if (in->xtlen && pos >= in->xt0 && pos - in->xt0 < in->xtlen) {
		uint32_t c = tfad_find(in->xtran, v->xtrack, 1);
		if (c) {
			v->xfc1 = c;
			v->xft = pos - in->xt0;
			v->xf = tfad_gain(c - 1, (float)v->xft);
			v->xf_step = 0;
		}
	}
	v->gm[0] = -1;   /* first block starts at its target gain */
	v->gv = -1;
	v->fresh = 1;
	{
		const SInst *ps0 = &g.inst[pl->inst];
		/* the region can end before the sound (comboup): bake what plays */
		uint32_t s0 = g.inst[pl->inst].start + (ii != pl->inst ? si->start : 0);
		/* a sound that starts with its event: FMOD drops its first block when effects are on its
		 * way (baked sounds have it dropped already: the mute then only silences silence) */
		int with_event = pos == pl->start && pl->start == 0;
		v->mute = with_event && g.ev_drop && g.ev_drop[in->ev] && !g.nofx ? FMOD_START_DROP : 0;
		if (with_event)
			bake_attach(v, in, si->bus != NONE ? si->bus : ps0->bus, pl->len + s0, s0);
		/* a jump into the middle of the sound (a loop region going back into it: the slider
		 * screams, jetpackloop, minigunloop): the baked one from there. Live effects would start
		 * there with nothing in them (~8 ms of silence, then a fade in), where FMOD's have been
		 * running all along: a gap at the first loop, the later ones smooth (measured offline). */
		else if (off >= s0 + FMOD_START_DROP)
			bake_attach(v, in, si->bus != NONE ? si->bus : ps0->bus, pl->len + s0, s0);
	}
	voice_seek(v, off);
}

/* a parameter as conditions see it: late on EV_STREAM events (params_delay) */
static float cond_param(const Inst *in, uint32_t p)
{
	if (in && (g.ev[in->ev].flags & EV_STREAM) && in->cv_ok && p < (uint32_t)g.nparm)
		return in->cv[p];
	return param_value(in, p);
}

/* 1 while the timeline is held at a sustain point at its position */
static int sus_held(const Inst *in)
{
	uint32_t tl = g.ev[in->ev].tl;
	for (int i = 0; i < g.nsus; i++) {
		const SSus *u = &g.sus[i];
		if (u->tl == tl && u->pos == in->pos) {
			float v = (g.ev[in->ev].flags & EV_STREAM) && in->cv_ok && u->param < (uint32_t)g.nparm
			          ? in->sv[u->param] : param_value(in, u->param);
			if (v >= u->lo - 0.001f && v <= u->hi + 0.001f)
				return 1;
		}
	}
	return 0;
}

static int cond_ok(const Inst *in, const STran *t)
{
	int acc = 1;
	for (uint32_t k = 0; k < t->cn; k++) {
		const SCond *c = &g.cond[t->cf + k];
		float v = cond_param(in, c->param);
		int r = v >= c->lo - 0.001f && v <= c->hi + 0.001f;
		if (k == 0 || c->op == 0)
			acc = r;
		else if (c->op == 1)
			acc = acc && r;
		else
			acc = acc || r;
	}
	return acc;
}

/* Transition fade curve c of a track (2 points, x in frames from the jump), as a level 0..1 on
 * FMOD's fader scale (tfad_gain). The curve shape bends the segment: negative under the straight
 * line (convex), positive over it. Measured with the game's fmodstudio.dll on pizzaface's phase 3
 * change (shape -1, 3.5 s): about 0.35 of the way to a quarter sine, on the fader scale (0 dB ->
 * -65 dB nearly straight in dB, then silence). */
static float tfad_eval(uint32_t c, float x)
{
	const SCurve *cv = &g.curve[c];
	const SCpt *p = g.cpt + cv->first;
	if (!cv->n)
		return 1;
	if (x <= p[0].x)
		return p[0].y;
	for (uint32_t i = 1; i < cv->n; i++)
		if (x < p[i].x) {
			float t = (x - p[i - 1].x) / (p[i].x - p[i - 1].x), y0 = p[i - 1].y, y1 = p[i].y;
			float s = p[i - 1].shape, a = 0.35f * (fabsf(s) > 1 ? 1 : fabsf(s)), h = t;
			if (s != 0) {
				int convex = s < 0, rising = y1 > y0;
				/* fraction of the way from y0 to y1: under the line = slow rise or fast fall */
				float bent = convex == rising ? 1.0f - cosf(t * 1.5707963f) : sinf(t * 1.5707963f);
				h = (1 - a) * t + a * bent;
			}
			return y0 + (y1 - y0) * h;
		}
	return p[cv->n - 1].y;
}

static float tfad_end(uint32_t c)
{
	const SCurve *cv = &g.curve[c];
	return cv->n ? g.cpt[cv->first + cv->n - 1].x : 0;
}

/* the curve transition t has for track `bus` in direction dir (0 out, 1 in), + 1; 0 = none */
static uint32_t tfad_find(uint32_t t, uint32_t bus, uint32_t dir)
{
	for (int i = 0; i < g.ntfad; i++)
		if (g.tfad[i].tran == t && g.tfad[i].bus == bus && g.tfad[i].dir == dir)
			return g.tfad[i].curve + 1;
	return 0;
}

static int tfad_any(uint32_t t)
{
	for (int i = 0; i < g.ntfad; i++)
		if (g.tfad[i].tran == t)
			return 1;
	return 0;
}

/* Jump the playhead. Voices of the old position stop (or fade out over `fade` frames while the
 * new ones fade in; with the transition's own curves, each track as its curve says). */
static void inst_jump(int slot, uint32_t dest, uint32_t fade, uint32_t tran)
{
	Inst *in = &g.in[slot];
	int curves = fade && tran != NONE && tfad_any(tran);
	if (g.trace)
		fprintf(stderr, "[sound] jump %s: %u -> %u (fade %u)\n", str_at(g.ev[in->ev].path), in->pos, dest, fade);
	for (int i = 0; i < MAX_VOICES; i++) {
		Voice *v = &g.voice[i];
		if (!v->active || v->inst != slot)
			continue;
		uint32_t c = curves ? tfad_find(tran, v->xtrack, 0) : 0;
		if (c) {
			/* scaled by where an earlier fade had it */
			v->place = -1;
			v->xfc1 = c;
			v->xft = 0;
			v->xf_step = 0;
		} else if (fade) {
			v->place = -1;
			v->xfc1 = 0;
			v->xf_step = -v->xf / (float)fade;
		} else
			voice_free(v);
	}
	memset(in->trig, 0, sizeof in->trig);
	in->pos = dest;
	in->arrived = dest;
	in->xtlen = 0;
	if (curves) {
		in->xtran = tran;
		in->xt0 = dest;
		in->xtlen = fade;
		const STl *tl = &g.tl[g.ev[in->ev].tl];
		for (uint32_t k = 0; k < tl->pn && k < MAX_PLACES; k++) {
			const SPlace *pl = &g.place[tl->pf + k];
			if (dest >= pl->start && dest < pl->start + pl->len) {
				in->trig[k] = 1;
				place_start(slot, tl->pf + k, dest, 1.0f, 0.0f);   /* its fade-in curve: place_start */
			}
		}
	} else if (fade) {
		/* new voices fade in */
		const STl *tl = &g.tl[g.ev[in->ev].tl];
		for (uint32_t k = 0; k < tl->pn && k < MAX_PLACES; k++) {
			const SPlace *pl = &g.place[tl->pf + k];
			if (dest >= pl->start && dest < pl->start + pl->len) {
				in->trig[k] = 1;
				place_start(slot, tl->pf + k, dest, 0.0f, 1.0f / (float)fade);
			}
		}
	}
}

/* Where transition t lands when taken at pos. Flag 4 (music section switches) keeps the place
 * in the song: the destination is offset by how far pos is into the transition region, wrapped
 * to the length of the destination's marker region (measured against the game's FMOD: entrance
 * -> remix at 20 s lands 20 s into the remix; remix -> medieval wraps by the medieval length). */
static uint32_t tran_dest(const Inst *in, const STran *t, uint32_t pos)
{
	if (!(t->flags & 4) || pos < t->a)
		return t->dest;
	uint32_t off = pos - t->a, len = 0;
	const STl *tl = &g.tl[g.ev[in->ev].tl];
	for (uint32_t k = 0; k < tl->mn; k++) {
		const SMark *m = &g.mark[tl->mf + k];
		if (m->pos == t->dest && m->len > len)
			len = m->len;
	}
	if (len)
		off %= len;
	return t->dest + off;
}

/* Starts instruments whose region contains the playhead, stops those whose region ended. */
static void timeline_update(int slot)
{
	Inst *in = &g.in[slot];
	const STl *tl = &g.tl[g.ev[in->ev].tl];
	for (uint32_t k = 0; k < tl->pn && k < MAX_PLACES; k++) {
		const SPlace *pl = &g.place[tl->pf + k];
		int inside = in->pos >= pl->start && in->pos < pl->start + pl->len;
		if (!inside) {
			if (in->trig[k]) {
				in->trig[k] = 0;
				for (int i = 0; i < MAX_VOICES; i++)
					if (g.voice[i].active && g.voice[i].inst == slot && g.voice[i].place == (int)(tl->pf + k)) {
						if (g.voice[i].bk && in->pos >= pl->start + pl->len) {
							/* past its end: the effect tail baked into it plays out (FMOD keeps
							 * running the bus effects after the sound) */
							g.voice[i].place = -1;
							g.voice[i].xf_step = 0;
						} else
							voice_free(&g.voice[i]);
					}
			}
		} else if (!in->trig[k]) {
			in->trig[k] = 1;
			place_start(slot, tl->pf + k, in->pos, 1.0f, 0.0f);
		}
	}
}

/* Frames from pos until the next thing on the timeline (instrument start/end, transition) or n.
 * *jump gets the transition to take now (or NONE). */
static uint32_t timeline_next(int slot, uint32_t n, uint32_t *jump)
{
	Inst *in = &g.in[slot];
	const STl *tl = &g.tl[g.ev[in->ev].tl];
	uint32_t pos = in->pos, best = n;
	*jump = NONE;
	for (uint32_t k = 0; k < tl->pn; k++) {
		const SPlace *pl = &g.place[tl->pf + k];
		if (pl->start > pos && pl->start - pos < best)
			best = pl->start - pos;
		uint32_t e = pl->start + pl->len;
		if (e > pos && e - pos < best)
			best = e - pos;
	}
	for (int i = 0; i < g.nsus; i++)
		if (g.sus[i].tl == g.ev[in->ev].tl && g.sus[i].pos > pos && g.sus[i].pos - pos < best)
			best = g.sus[i].pos - pos;
	uint32_t when = NONE;
	for (uint32_t k = 0; k < tl->tn; k++) {
		const STran *t = &g.tran[tl->tf + k];
		uint32_t at;
		if (t->flags != 2 && t->b > t->a) {   /* transition region [a, b): jump while inside */
			if (t->dest >= t->a && t->dest < t->b)
				continue;                     /* into itself: would jump forever */
			if (pos >= t->a && pos < t->b && !(pos == in->arrived && t->dest == pos))
				at = pos;
			else if (t->a > pos && t->a - pos < n)
				at = t->a;
			else
				continue;
		} else if (t->flags == 2) {   /* loop region: back to its start on reaching its end */
			if (t->a > pos && t->a - pos <= n)
				at = t->a;
			else
				continue;
		} else {                      /* transition marker */
			if (t->a >= pos && t->a - pos < n && !(t->a == pos && pos == in->arrived && pos != 0))
				at = t->a;
			else
				continue;
		}
		if (!cond_ok(in, t))
			continue;
		if (when == NONE || at < when || (at == when && g.tran[*jump].flags == 2 && t->flags != 2)) {
			when = at;
			*jump = tl->tf + k;
		}
	}
	if (when != NONE) {
		if (when - pos < best)
			best = when - pos;
		if (when != pos + best)
			*jump = NONE;   /* something else comes first; looked at again then */
	}
	return best;
}

/* Output gains of a voice: m[0] in L -> out L, m[1] in L -> out R, m[2] in R -> out L,
 * m[3] in R -> out R (a mono voice uses m[0], m[1]). 3D events: FMOD's panning measured from the
 * game's own fmodstudio.dll (audio_pan.h): it depends only on the left/right offset, while the
 * distance rolloff uses the full distance. 2D events pass through. */
static void spatial(const Inst *in, int channels, float *m)
{
	const SEvent *ev = &g.ev[in->ev];
	if (!(ev->flags & EV_3D)) {
		/* mono is centre-panned, 3 dB down on each side (measured: 2D mono events) */
		m[0] = channels == 1 ? 0.70710678f : 1.0f;
		m[1] = channels == 1 ? 0.70710678f : 0.0f;
		m[2] = 0;
		m[3] = 1;
		return;
	}
	float dx = in->x - g.lx, dy = in->y - g.ly;
	float d = sqrtf(dx * dx + dy * dy);
	float att = 1;
	if (d > ev->smin) {
		if (d >= ev->smax)
			att = 0;
		else {
			float t = 1.0f - (d - ev->smin) / (ev->smax - ev->smin);
			att = ev->srolloff == 1.0f ? t : t * t;   /* 0 = linear squared (all of them), 1 = linear */
		}
	}
	float ax = fabsf(dx) / PAN_STEP;
	int i = (int)ax;
	float f = ax - (float)i;
	if (i >= PAN_N - 1) {
		i = PAN_N - 2;
		f = 1;
	}
	if (channels == 1) {
		float l = pan_mono[i][0] + (pan_mono[i + 1][0] - pan_mono[i][0]) * f;
		float r = pan_mono[i][1] + (pan_mono[i + 1][1] - pan_mono[i][1]) * f;
		m[0] = (dx >= 0 ? l : r) * att;
		m[1] = (dx >= 0 ? r : l) * att;
		m[2] = m[3] = 0;
		return;
	}
	float a[4];
	for (int k = 0; k < 4; k++)
		a[k] = pan_stereo[i][k] + (pan_stereo[i + 1][k] - pan_stereo[i][k]) * f;
	for (int k = 0; k < 4; k++)
		m[k] = (dx >= 0 ? a[k] : a[3 - k]) * att;
}

/* Attack/release envelope: gain (dB) along the fade, 0 = full .. 1 = silent. FMOD fades along
 * its fader scale; measured from the game's fmodstudio.dll (bombfuse, 1000 ms release). */
static const float env_curve[17] = { 0.0f, -2.7f, -5.4f, -8.0f, -10.6f, -13.2f, -15.8f, -18.5f, -21.6f, -25.3f,
                                     -29.1f, -34.0f, -39.2f, -45.6f, -52.8f, -62.6f, -80.0f };

static float env_gain(float level)
{
	if (level >= 1)
		return 1;
	if (level <= 0)
		return 0;
	float u = (1.0f - level) * 16.0f;
	int i = (int)u;
	if (i >= 16)
		return 0;
	return db2lin(env_curve[i] + (env_curve[i + 1] - env_curve[i]) * (u - (float)i));
}

/* a transition fade curve's gain: its level on FMOD's fader scale */
static float tfad_gain(uint32_t c, float x)
{
	return env_gain(tfad_eval(c, x));
}

static float mixL[BLOCK], mixR[BLOCK], limL[BLOCK], limR[BLOCK], tmpL[RS_CAP > BLOCK ? RS_CAP : BLOCK], tmpR[RS_CAP > BLOCK ? RS_CAP : BLOCK];

/* Loads the beginning of the music tracks that start within the next `ahead` frames of an
 * instance's timeline: asked for only when they started, they lost their first moments to the
 * memory card (one of event:/music/hub's starts 50 ms in; songs made of an intro and a loop).
 * 1 when all of it is loaded. */
static int prefetch_ahead(int slot, uint32_t ahead)
{
	const Inst *in = &g.in[slot];
	const STl *tl = &g.tl[g.ev[in->ev].tl];
	int ready = 1;
	for (uint32_t k = 0; k < tl->pn && k < MAX_PLACES; k++) {
		const SPlace *pl = &g.place[tl->pf + k];
		if (pl->start <= in->pos || pl->start - in->pos > ahead)
			continue;
		const SInst *si = &g.inst[pl->inst];
		if (si->kind != 0 || si->ref == NONE || si->ref >= (uint32_t)g.nwave || g.wave[si->ref].resident)
			continue;
		const SWave *w = &g.wave[si->ref];
		uint32_t at = 0;
		const SSeek *sk = g.seek + w->seek_first;
		for (uint32_t j = 0; j < w->seek_n && sk[j].gran <= si->start; j++)
			at = sk[j].off;
		Stream *s = stream_get(si->ref, at);
		if (!s)
			continue;
		s->refs--;   /* held by pre_until instead */
		s->pre_until = g.tick + 128;
		s->pre_c0 = at / CHUNK;
		s->pre_c1 = (at + STREAM_READY < w->len ? at + STREAM_READY : w->len - 1) / CHUNK;
		for (uint32_t c = s->pre_c0; c <= s->pre_c1; c++)
			if (!s->loaded[c])
				ready = 0;
	}
	return ready;
}

/* The start of an EV_STREAM event: its sounds are set up (so their streams are read) but nothing
 * plays and the timeline stays put for STREAM_START_DELAY frames and until the data its voices
 * begin with is loaded. 1 while it waits. */
static int inst_preroll(int slot, int n)
{
	Inst *in = &g.in[slot];
	if (in->state != ST_PLAYING) {
		in->pre_done = 1;
		return 0;
	}
	timeline_update(slot);
	int ready = g.offline || prefetch_ahead(slot, STREAM_SOON / 4);
	for (int i = 0; i < MAX_VOICES && ready; i++) {
		Voice *v = &g.voice[i];
		if (!v->active || v->inst != slot || !v->st || g.offline)
			continue;
		const SWave *w = &g.wave[v->wave];
		uint32_t c0 = v->rd / CHUNK, c1 = (v->rd + STREAM_READY < w->len ? v->rd + STREAM_READY : w->len - 1) / CHUNK;
		for (uint32_t c = c0; c <= c1 && c < v->st->nchunks; c++)
			if (!v->st->loaded[c]) {
				v->st->want = (int)c;
				ready = 0;
				break;
			}
	}
	if (in->pre_n < STREAM_START_DELAY || (!ready && in->pre_n < STREAM_START_DELAY + STREAM_WAIT_MAX)) {
		in->pre_n += (uint32_t)n;
		return 1;
	}
	in->pre_done = 1;
	/* for the log: the slowest start since the last [sound] line */
	if (in->pre_n >= g.st_pre_max) {
		g.st_pre_max = in->pre_n;
		g.st_pre_ev = in->ev;
		g.st_pre_late = !ready;
	}
	return 0;
}

static void inst_process(int slot, int n)
{
	Inst *in = &g.in[slot];
	const SEvent *ev = &g.ev[in->ev];
	if ((ev->flags & EV_STREAM) && !in->pre_done && inst_preroll(slot, n))
		return;
	if ((ev->flags & EV_STREAM) && !g.offline && in->state == ST_PLAYING && (g.tick + (uint64_t)slot) % 32 == 0)
		prefetch_ahead(slot, STREAM_SOON);
	float ev_db = ev->ibus != NONE ? chain_db(ev->ibus, in, NULL) : 0;
	float sm[2][4];
	spatial(in, 1, sm[0]);
	spatial(in, 2, sm[1]);
	const EvGraph *gr = g.evg[in->ev];
	InstFx *F = gr && !g.nofx ? inst_fx(in) : NULL;
	if (!F)
		gr = NULL;
	float *oL = g.ev_lim[in->ev] ? limL : mixL, *oR = g.ev_lim[in->ev] ? limR : mixR;
	int done = 0, jumps = 0;
	while (done < n) {
		uint32_t seg = (uint32_t)(n - done), jump = NONE;
		int held = 0;
		if (in->state == ST_PLAYING || in->state == ST_STOPPING) {
			timeline_update(slot);
			seg = timeline_next(slot, seg, &jump);
			if (g.nsus && sus_held(in)) {
				/* at a sustain point: the cursor waits; sounds starting here wait too (their
				 * streams load meanwhile), the ones already playing go on */
				held = 1;
				seg = (uint32_t)(n - done);
				jump = NONE;
			}
			if (jump != NONE && seg == 0) {
				const STran *t = &g.tran[jump];
				jump = NONE;
				if (jumps++ < 4) {
					inst_jump(slot, tran_dest(in, t, in->pos), t->fade, (uint32_t)(t - g.tran));
					continue;
				}
			}
			if (seg == 0)
				seg = 1;
		}
		/* mix this instance's voices for seg frames */
		float env_a = env_gain(in->env), env_b = env_gain(in->env + in->env_step * (float)seg);
		float env_d = (env_b - env_a) / (float)seg;
		if (gr)
			for (int i = 0; i < gr->n; i++) {
				F->used[i] = 0;
				memset(F->buf[i][0], 0, sizeof(float) * seg);
				memset(F->buf[i][1], 0, sizeof(float) * seg);
			}
		for (int i = 0; i < MAX_VOICES; i++) {
			Voice *v = &g.voice[i];
			if (!v->active || v->inst != slot)
				continue;
			if (held && v->place >= 0 && g.place[v->place].start == in->pos)
				continue;
			if (v->xfc1) {
				/* along its transition fade curve: a straight ramp over the segment */
				uint32_t c = v->xfc1 - 1;
				float a = tfad_gain(c, (float)v->xft), b = tfad_gain(c, (float)(v->xft + seg));
				v->xf = a;
				v->xf_step = (b - a) / (float)seg;
				v->xft += seg;
				if ((float)v->xft >= tfad_end(c))
					v->xfc1 = 0;   /* ends at its last value */
			}
			const SInst *si = &g.inst[v->sub];
			uint32_t placed = v->place >= 0 ? g.place[v->place].inst : (uint32_t)v->sub;
			const SInst *ps = &g.inst[placed];
			float db = prop_value(si->pf, si->pn, PROP_VOLUME, si->volume, in);
			if (placed != (uint32_t)v->sub)
				db += prop_value(ps->pf, ps->pn, PROP_VOLUME, ps->volume, in);
			float fade = prop_value(ps->pf, ps->pn, PROP_FADE, 1.0f, in);
			uint32_t bus = si->bus != NONE ? si->bus : ps->bus, root = NONE;
			db += chain_db(bus, in, &root);
			if (root != ev->mbus && ev->mbus != NONE)
				db += chain_db(ev->mbus, in, NULL);
			uint32_t vbus = si->bus != NONE ? si->bus : ps->bus;
			float det_db;
			float pitch = ps->pitch + (placed != (uint32_t)v->sub ? si->pitch : 0) + v->rand_st + inst_detune(in, vbus, &det_db) +
			              prop_value(ps->pf, ps->pn, PROP_PITCH, 0, in);
			v->rate = pitch == 0 ? 1.0 : pow(2.0, pitch / 12.0);
			db += det_db;
			float gain = db2lin(db + ev_db) * fade;
			const float *sp = sm[voice_chans(v) > 1 ? 1 : 0];
			int node = gr && !v->bk ? graph_node((EvGraph *)gr, bus) : -1;
			if (node >= 0) {
				/* through the effect graph: the voice goes into its bus at its own gain (instrument
				 * volume, fade, crossfade); buses, envelope and panning come after the effects */
				float vdb = db - chain_db(bus, in, NULL) - (root != ev->mbus && ev->mbus != NONE ? chain_db(ev->mbus, in, NULL) : 0);
				float gv = db2lin(vdb) * fade, cgv = v->gv < 0 ? gv : v->gv, dgv = (gv - cgv) / (float)seg;
				int alive = voice_render(v, tmpL, tmpR, (int)seg);
				float xf = v->xf;
				float *bL = F->buf[node][0], *bR = F->buf[node][1];   /* the segment, from 0 */
				int mono = g.wave[v->wave].channels == 1, two = gr->chans[node] == 2;
				if (two && mono) {   /* mono into a stereo bus: centre, 3 dB down each side */
					cgv *= 0.70710678f;
					dgv *= 0.70710678f;
				}
				for (uint32_t k = 0; k < seg; k++) {
					float m = xf * cgv;
					bL[k] += tmpL[k] * m;
					if (two)
						bR[k] += (mono ? tmpL[k] : tmpR[k]) * m;
					cgv += dgv;
					if (v->xf_step != 0) {
						xf += v->xf_step;
						if (xf > 1) {
							xf = 1;
							v->xf_step = 0;
						}
						if (xf < 0)
							xf = 0;
					}
				}
				F->used[node] = 1;
				v->gv = gv;
				for (int k = 0; k < 4; k++)
					v->gm[k] = gain * sp[k];   /* how loud it is, for choosing the decoded voices */
				v->xf = xf;
				v->fresh = 0;
				if (!alive || (v->place < 0 && xf <= 1e-6f && !v->xfc1))
					voice_free(v);
				continue;
			}
			float tg[4], cg[4], dg[4];
			for (int k = 0; k < 4; k++) {
				tg[k] = gain * sp[k];
				cg[k] = v->gm[0] < 0 ? tg[k] : v->gm[k];
				dg[k] = (tg[k] - cg[k]) / (float)seg;
			}
			int alive = voice_render(v, tmpL, tmpR, (int)seg);
			float xf = v->xf, e = env_a;
			int mono = voice_chans(v) == 1;
			for (uint32_t k = 0; k < seg; k++) {
				float m = xf * e, l = tmpL[k] * m, r = tmpR[k] * m;
				if (mono) {
					oL[done + k] += l * cg[0];
					oR[done + k] += l * cg[1];
				} else {
					oL[done + k] += l * cg[0] + r * cg[2];
					oR[done + k] += l * cg[1] + r * cg[3];
				}
				cg[0] += dg[0];
				cg[1] += dg[1];
				cg[2] += dg[2];
				cg[3] += dg[3];
				if (v->xf_step != 0) {
					xf += v->xf_step;
					if (xf > 1) {
						xf = 1;
						v->xf_step = 0;
					}
					if (xf < 0)
						xf = 0;
				}
				e += env_d;
			}
			memcpy(v->gm, tg, sizeof tg);
			v->xf = xf;
			v->fresh = 0;
			if (!alive || (v->place < 0 && xf <= 1e-6f && !v->xfc1))
				voice_free(v);
		}
		int tails = 0;
		if (gr) {
			/* buses, children first: effects, fader, then into the parent or out of the event */
			for (int oi = 0; oi < gr->n; oi++) {
				int i = gr->order[oi];
				if (!F->used[i] && !F->tail[i])
					continue;
				float *L = F->buf[i][0], *R = F->buf[i][1];
				int ch = gr->chans[i], t = 0, pa = gr->parent[i];
				/* effects before the panner on the bus's own channels; on the event's top bus the
				 * ones after the panner work on the panned stereo sound */
				int npre = pa < 0 && gr->prepan[i] >= 0 ? gr->prepan[i] : gr->nfx[i];
				for (int k = 0; k < npre; k++) {
					if (!F->st[i][k])
						continue;
					float pr[24];
					int np = fx_params(gr->fx[i][k], in, F->rnd[i][k], pr);
					t |= fx_process(F->st[i][k], pr, np, L, R, (int)seg, ch, !F->used[i]);
				}
				uint32_t b = gr->bus[i];
				float gb = db2lin(bus_db(b, in)), cgb = F->gprev[i] < 0 ? gb : F->gprev[i];
				F->gprev[i] = gb;
				if (pa >= 0) {
					int pch = gr->chans[pa];
					if (pch == 2 && ch == 1) {   /* mono into a stereo bus: centre, 3 dB down each side */
						cgb *= 0.70710678f;
						gb *= 0.70710678f;
					}
					float dgb = (gb - cgb) / (float)seg;
					float *PL = F->buf[pa][0], *PR = F->buf[pa][1];
					for (uint32_t k = 0; k < seg; k++, cgb += dgb) {
						PL[k] += L[k] * cgb;
						if (pch == 2)
							PR[k] += (ch == 2 ? R[k] : L[k]) * cgb;
					}
					F->used[pa] = 1;
					F->tail[i] = t;
					tails |= t;
					continue;
				}
				/* out of the event: the rest of the gain, envelope, panning, then the effects that
				 * follow the panner */
				static float sL[BLOCK], sR[BLOCK];
				float rest = db2lin(ev_db + (b != ev->mbus && ev->mbus != NONE ? chain_db(ev->mbus, in, NULL) : 0));
				const float *sp = sm[ch == 2 ? 1 : 0];
				float g0 = cgb * rest, dgr = (gb - cgb) * rest / (float)seg, e = env_a;
				for (uint32_t k = 0; k < seg; k++) {
					float m = g0 * e, l = L[k] * m;
					if (ch == 1) {
						sL[k] = l * sp[0];
						sR[k] = l * sp[1];
					} else {
						float r = R[k] * m;
						sL[k] = l * sp[0] + r * sp[2];
						sR[k] = l * sp[1] + r * sp[3];
					}
					g0 += dgr;
					e += env_d;
				}
				for (int k = npre; k < gr->nfx[i]; k++) {
					if (!F->st[i][k])
						continue;
					float pr[24];
					int np = fx_params(gr->fx[i][k], in, F->rnd[i][k], pr);
					t |= fx_process(F->st[i][k], pr, np, sL, sR, (int)seg, 2, !F->used[i]);
				}
				F->tail[i] = t;
				tails |= t;
				for (uint32_t k = 0; k < seg; k++) {
					oL[done + k] += sL[k];
					oR[done + k] += sR[k];
				}
			}
		}
		in->env += in->env_step * (float)seg;
		if (in->env >= 1) {
			in->env = 1;
			if (in->env_step > 0)
				in->env_step = 0;
		}
		if (in->state == ST_STOPPING && in->env <= 0) {
			in->env = 0;
			inst_kill_voices(slot);
			in->state = ST_STOPPED;
			break;
		}
		if ((in->state == ST_PLAYING || in->state == ST_STOPPING) && !held) {
			in->pos += seg;
			if (jump != NONE && jumps++ < 4) {
				done += (int)seg;
				inst_jump(slot, tran_dest(in, &g.tran[jump], in->pos), g.tran[jump].fade, jump);
				continue;
			}
			if (in->pos >= g.ev_end[in->ev]) {
				int any = 0;
				for (int i = 0; i < MAX_VOICES; i++)
					if (g.voice[i].active && g.voice[i].inst == slot)
						any = 1;
				if (!any && !tails) {   /* effect tails (echo, reverb) play out first */
					in->state = ST_STOPPED;
					break;
				}
			}
		}
		done += (int)seg;
	}
}

/* ------------------------------------------------------------------ mixing */

/* Decodes only the g.real_cap most audible voices; the others go virtual (keep time silently) and
 * come back when there is room, as FMOD does with more voices than channels. */
static void choose_real_voices(void)
{
	float aud[MAX_VOICES];
	int nact = 0;
	for (int i = 0; i < MAX_VOICES; i++) {
		Voice *v = &g.voice[i];
		aud[i] = -1;
		if (!v->active || v->dead || v->inst < 0)
			continue;
		const Inst *in = &g.in[v->inst];
		if (v->gm[0] < 0)
			aud[i] = 100.0f;   /* just started: real */
		else {
			float m = fabsf(v->gm[0]);
			for (int k = 1; k < 4; k++)
				if (fabsf(v->gm[k]) > m)
					m = fabsf(v->gm[k]);
			aud[i] = m * (v->xf_step != 0 || v->xf < 1 ? v->xf : 1.0f) * env_gain(in->env);
		}
		nact++;
	}
	int nreal = 0, nvirt = 0;
	/* threshold: the real_cap-th loudest */
	float thr = -1;
	if (nact > g.real_cap) {
		float tmp[MAX_VOICES];
		int nt = 0;
		for (int i = 0; i < MAX_VOICES; i++)
			if (aud[i] >= 0)
				tmp[nt++] = aud[i];
		for (int a = 0; a < g.real_cap; a++) {   /* partial selection sort, descending */
			int best = a;
			for (int b = a + 1; b < nt; b++)
				if (tmp[b] > tmp[best])
					best = b;
			float t = tmp[a];
			tmp[a] = tmp[best];
			tmp[best] = t;
		}
		thr = tmp[g.real_cap - 1];
	}
	for (int i = 0; i < MAX_VOICES; i++) {
		if (aud[i] < 0)
			continue;
		Voice *v = &g.voice[i];
		int real = aud[i] >= thr && nreal < g.real_cap;
		if (real) {
			nreal++;
			if (v->virt)
				voice_wake(v);
		} else {
			nvirt++;
			if (!v->virt)
				voice_go_virtual(v);
		}
	}
	if (nvirt > g.nvirt_max)
		g.nvirt_max = nvirt;
	if (nreal > g.nreal_max)
		g.nreal_max = nreal;
}

/* The sound-effects group's limiter: gain follows the peak down at once, back up over the
 * release time. Linked channels, no look-ahead. */
static void limit_block(int n)
{
	float rel = 1.0f - expf(-1.0f / (g.lim_release * 0.001f * (float)AUDIO_RATE));
	float env = g.lim_env;
	for (int i = 0; i < n; i++) {
		float l = limL[i] * g.lim_gain, r = limR[i] * g.lim_gain;
		float pk = fabsf(l) > fabsf(r) ? fabsf(l) : fabsf(r);
		float want = pk > g.lim_ceiling ? g.lim_ceiling / pk : 1.0f;
		if (want < env)
			env = want;
		else
			env += (want - env) * rel;
		limL[i] = l * env;
		limR[i] = r * env;
	}
	g.lim_env = env;
}

static void params_seek(int n);

/* *cur follows v `delay` frames late; *q is the newest value waiting, due in *left frames */
static void late_step(float *cur, float *q, uint32_t *left, float v, int n, uint32_t delay)
{
	if (*left) {
		*left = *left > (uint32_t)n ? *left - (uint32_t)n : 0;
		if (!*left)
			*cur = *q;
	}
	if (v != *q) {
		*q = v;
		if (!*left)
			*left = delay;
	}
}

/* the late parameter view of EV_STREAM events (see STREAM_LOOKAHEAD) */
static void params_delay(int n)
{
	for (int s = 0; s < MAX_INST; s++) {
		Inst *in = &g.in[s];
		if (in->state == ST_FREE || in->ev < 0 || !(g.ev[in->ev].flags & EV_STREAM))
			continue;
		int playing = (in->state == ST_PLAYING || in->state == ST_STOPPING) && !in->hold;
		for (int p = 0; p < g.nparm && p < MAX_PARAMS; p++) {
			float v = param_value(in, (uint32_t)p);
			if (!playing || !in->cv_ok) {   /* values from before the start count at once */
				in->cv[p] = in->qv[p] = in->sv[p] = in->sq[p] = v;
				in->qn[p] = in->sn[p] = 0;
				continue;
			}
			late_step(&in->cv[p], &in->qv[p], &in->qn[p], v, n, STREAM_LOOKAHEAD);
			late_step(&in->sv[p], &in->sq[p], &in->sn[p], v, n, STREAM_START_DELAY);
		}
		in->cv_ok = playing;
	}
}

static void mix_block(int n)
{
	memset(mixL, 0, sizeof(float) * (size_t)n);
	memset(mixR, 0, sizeof(float) * (size_t)n);
	memset(limL, 0, sizeof(float) * (size_t)n);
	memset(limR, 0, sizeof(float) * (size_t)n);
	g.tick++;
	params_seek(n);
	params_delay(n);
	for (int s = 0; s < MAX_INST; s++) {
		Inst *in = &g.in[s];
		if ((in->state == ST_PLAYING || in->state == ST_STOPPING) && !in->paused && !in->hold) {
			uint64_t t0 = now_us();
			inst_process(s, n);
			uint32_t dt = (uint32_t)(now_us() - t0);
			g.st_proc_us += dt;
			if (g.st_ev_us && in->ev >= 0 && in->ev < g.nev)
				g.st_ev_us[in->ev] += dt;
			/* a game call waiting for the lock gets it now, not after the whole block: an
			 * event with effects can take milliseconds, and the game's frame waited for all
			 * of them (760 ms of waiting per 5 s in Ancient Cheese). Between events nothing
			 * the mixer holds is half done; the calls only set flags and start voices, and
			 * instances are freed only when not playing. */
			if (__atomic_load_n(&g.api_waiting, __ATOMIC_SEQ_CST)) {
				mx_unlock(&g.mx);
				uint64_t tw = now_us();
				while (__atomic_load_n(&g.api_waiting, __ATOMIC_SEQ_CST) && now_us() - tw < 500)
					;
				mx_lock(&g.mx);
			}
		}
		if (in->state == ST_STOPPED && in->released)
			inst_free(s);
	}
}

void audio_mix(int16_t *out, int frames)
{
	if (!g.ok) {
		memset(out, 0, sizeof(int16_t) * 2 * (size_t)frames);
		return;
	}
	uint64_t t0 = now_us();
	int total = frames;
	while (frames > 0) {
		int n = frames > BLOCK ? BLOCK : frames;
		/* 1. pick the voices that need decoding, 2. decode them with the lock released (the game's
		 * fmod_* calls only wait for steps 1 and 3), 3. mix from the decoded frames */
		static int fill_list[MAX_VOICES];
		static uint32_t fill_want[MAX_VOICES];
		int nfill = 0, ahead = -1;
		mx_lock(&g.mx);
		choose_real_voices();
		for (int i = 0; i < MAX_VOICES; i++) {
			Voice *v = &g.voice[i];
			if (!v->active || v->dead || v->ended || v->virt || !v->dec || v->inst < 0 || g.in[v->inst].paused)
				continue;
			uint32_t want = (uint32_t)((double)n * v->rate * 2.0) + 64, have = fifo_count(v);
			/* music can be decoded early: the neediest track, in a block with little else to do */
			int early = v->st && have < MUSIC_AHEAD;
			if (early && (g.ev[g.in[v->inst].ev].flags & EV_STREAM) && !g.in[v->inst].pre_done)
				want = 0;   /* still waiting to start (inst_preroll): one track per block */
			if (early && have >= want && (ahead < 0 || have < fifo_count(&g.voice[ahead])))
				ahead = i;
			if (have >= want)
				continue;
			v->busy = 1;
			fill_list[nfill] = i;
			fill_want[nfill++] = want;
		}
		/* tracks that play in step (the hub's) would otherwise all need a packet in the same
		 * block, and all their first ones in the event's first */
		if (ahead >= 0 && nfill < 2) {
			g.voice[ahead].busy = 1;
			fill_list[nfill] = ahead;
			fill_want[nfill++] = fifo_count(&g.voice[ahead]) + 1;
		}
		mx_unlock(&g.mx);
		uint64_t td = now_us();
		for (int k = 0; k < nfill; k++) {
			int waiting = 0;
			dec_fill(&g.voice[fill_list[k]], fill_want[k], &waiting);
		}
		g.st_dec_us += (uint32_t)(now_us() - td);
		mx_lock(&g.mx);
		for (int k = 0; k < nfill; k++) {
			Voice *v = &g.voice[fill_list[k]];
			v->busy = 0;
			if (v->dead)
				voice_free(v);
		}
		mix_block(n);
		mx_unlock(&g.mx);
		limit_block(n);
		for (int i = 0; i < n; i++) {
			float l = (mixL[i] + limL[i]) * 32767.0f, r = (mixR[i] + limR[i]) * 32767.0f;
			out[2 * i] = (int16_t)(l > 32767 ? 32767 : l < -32768 ? -32768 : l);
			out[2 * i + 1] = (int16_t)(r > 32767 ? 32767 : r < -32768 ? -32768 : r);
		}
		out += 2 * n;
		frames -= n;
		g.st_frames += (uint32_t)n;
	}
	uint64_t took = now_us() - t0;
	g.st_mix_us += (uint32_t)took;
	if (took > g.st_mix_max)
		g.st_mix_max = (uint32_t)took;
	/* keep the decoding within the time there is: fewer real voices when mixing gets close to
	 * real time (crackling), more again once there is room */
	float load = (float)((double)took * AUDIO_RATE / 1e6 / (double)(total > 0 ? total : 1));
	g.load += (load - g.load) * 0.1f;
	if (g.fixed_cap)
		return;
	/* (a slow block or two is fine, main_vita.c queues some ahead: only the average counts) */
	if (g.load > 0.80f && g.real_cap > REAL_MIN)
		g.real_cap--;
	else if (g.load < 0.62f && g.real_cap < REAL_MAX)
		g.real_cap++;
}

static void api_lock(void);

void audio_stats(uint32_t *mix_us, uint32_t *mixed_frames, int *voices, int *instances, uint32_t *underruns)
{
	api_lock();   /* the game thread's lock: the mixer lets go between events */
	*mix_us = g.st_mix_us;
	*mixed_frames = g.st_frames;
	*underruns = g.st_under;
	g.st_mix_us = g.st_frames = 0;
	int nv = 0, ni = 0;
	for (int i = 0; i < MAX_VOICES; i++)
		nv += g.voice[i].active;
	for (int i = 0; i < MAX_INST; i++)
		ni += g.in[i].state == ST_PLAYING || g.in[i].state == ST_STOPPING;
	*voices = nv;
	*instances = ni;
	mx_unlock(&g.mx);
}

void audio_note_underrun(void) { g.st_under++; }

void audio_log_stats(void)
{
	if (!g.ok)
		return;
	uint32_t us, frames, under;
	int voices, insts;
	audio_stats(&us, &frames, &voices, &insts, &under);
	/* mixing time against the playing time of what was mixed */
	double play_us = frames * 1e6 / AUDIO_RATE;
	/* the game thread: the lock that makes the mixer let go between events (a plain lock
	 * waited for a whole mixed block, ~10 ms on the console every 2 s) */
	api_lock();
	uint32_t pre_max = g.st_pre_max, mix_max = g.st_mix_max;
	int pre_ev = g.st_pre_ev, pre_late = g.st_pre_late;
	g.st_pre_max = g.st_mix_max = 0;
	uint32_t wait = g.st_wait_us, wmax = g.st_wait_max, calls = g.st_calls, waits = g.st_waits;
	g.st_wait_us = g.st_wait_max = g.st_calls = g.st_waits = 0;
	int nreal_max = g.nreal_max, nvirt_max = g.nvirt_max;
	g.nreal_max = g.nvirt_max = 0;
	uint32_t dec = g.st_dec_us, proc = g.st_proc_us;
	g.st_dec_us = g.st_proc_us = 0;
	int top[4] = { -1, -1, -1, -1 };
	uint32_t topus[4] = { 0 };
	if (g.st_ev_us) {
		for (int e = 0; e < g.nev; e++) {
			uint32_t u = g.st_ev_us[e];
			g.st_ev_us[e] = 0;
			for (int k = 0; k < 4; k++)
				if (u > topus[k]) {
					for (int j = 3; j > k; j--)
						top[j] = top[j - 1], topus[j] = topus[j - 1];
					top[k] = e, topus[k] = u;
					break;
				}
		}
	}
	mx_unlock(&g.mx);
	if (pre_max)
		fprintf(stderr, "[sound] music started %u ms after its call%s: %s\n", pre_max / 48, pre_late ? " (not all loaded)" : "",
		        str_at(g.ev[pre_ev].path));
	fprintf(stderr, "[sound] longest mix %.1f ms (for 10.7 ms of sound)\n", mix_max / 1000.0);
	{
		/* instances the game holds (it must release them), and which events have the most */
		static uint16_t *cnt;
		int total = 0;
		if (!cnt)
			cnt = malloc(sizeof *cnt * (size_t)g.nev);
		if (cnt) {
			memset(cnt, 0, sizeof *cnt * (size_t)g.nev);
			for (int i = 0; i < MAX_INST; i++)
				if (g.in[i].state != ST_FREE && g.in[i].ev >= 0 && g.in[i].ev < g.nev) {
					cnt[g.in[i].ev]++;
					total++;
				}
			fprintf(stderr, "[sound] %d of %d instances held:", total, MAX_INST);
			for (int k = 0; k < 6; k++) {
				int best = -1;
				for (int e = 0; e < g.nev; e++)
					if (cnt[e] && (best < 0 || cnt[e] > cnt[best]))
						best = e;
				if (best < 0)
					break;
				fprintf(stderr, " %s %d", str_at(g.ev[best].path), cnt[best]);
				cnt[best] = 0;
			}
			fprintf(stderr, "\n");
		}
	}
	fprintf(stderr, "[sound] mixing %.1f%% of a core, %d voices, %d events playing, %u underruns, music cache %u KB; "
	        "game: %u calls, %u waited, %.2f ms in all (longest %.2f ms); voices decoded at most %d (limit now %d), %d kept silent\n",
	        play_us > 0 ? 100.0 * us / play_us : 0.0, voices, insts, under, g.stream_bytes / 1024, calls,
	        waits, wait / 1000.0, wmax / 1000.0, nreal_max, g.real_cap, nvirt_max);
	if (play_us > 0) {
		/* where the mixing time went: decoding (lock released), events (under the lock), and the
		 * costliest events; the rest is the limiter and the output conversion */
		fprintf(stderr, "[sound] decoding %.1f%% (cache %u KB, %u plays from it, %u decoded), baked %d of %d sounds (%u KB, %u plays), events %.1f%%:",
		        100.0 * dec / play_us, g.pcm_bytes / 1024, g.st_pcm_hits, g.st_pcm_misses, bake_ready_n(), g.nbake, g.bake_bytes / 1024,
		        g.st_bake_plays, 100.0 * proc / play_us);
		g.st_pcm_hits = g.st_pcm_misses = g.st_bake_plays = 0;
		for (int k = 0; k < 4 && top[k] >= 0 && topus[k]; k++)
			fprintf(stderr, " %s %.1f%%", str_at(g.ev[top[k]].path), 100.0 * topus[k] / play_us);
		fprintf(stderr, "\n");
	}
}

/* ------------------------------------------------------------------ loader thread */

/* How many chunks are loaded from where a stream is being read (by its neediest voice) on, and
 * the first missing one after them (wrapping: music loops). */
static uint32_t stream_lead(const Stream *s, int *missing)
{
	uint32_t lead = s->nchunks, at = (uint32_t)s->want % s->nchunks;
	for (int i = 0; i < MAX_VOICES; i++) {
		const Voice *v = &g.voice[i];
		if (!v->active || v->st != s)
			continue;
		uint32_t c = v->rd / CHUNK % s->nchunks, n = 0;
		while (n < s->nchunks && s->loaded[(c + n) % s->nchunks])
			n++;
		if (n < lead) {
			lead = n;
			at = c;
		}
	}
	uint32_t n = 0;
	while (n < s->nchunks && s->loaded[(at + n) % s->nchunks])
		n++;
	*missing = (int)((at + n) % s->nchunks);
	return n;
}

/* Reads one chunk of music. The stream with the least loaded ahead of it comes first, so music
 * made of several tracks in step (event:/music/hub: one per floor) loads them side by side.
 * Reading on from one stream's last chunk made the others wait for that whole file: the hub
 * music began seconds late, and its last tracks then had to catch up (a 72 ms mix). */
static int io_step(void)
{
	mx_lock(&g.mx);
	Stream *best = NULL;
	int chunk = -1;
	uint32_t best_lead = 0;
	for (int i = 0; i < MAX_STREAMS; i++) {
		Stream *s = &g.streams[i];
		if (!s->used || s->nloaded >= s->nchunks)
			continue;
		int c = -1;
		uint32_t lead;
		if (s->refs)
			lead = stream_lead(s, &c);
		else {
			/* coming up (prefetch_ahead): just its beginning, after what plays now */
			if (s->pre_until <= g.tick)
				continue;
			for (uint32_t k = s->pre_c0; k <= s->pre_c1 && c < 0; k++)
				if (!s->loaded[k])
					c = (int)k;
			if (c < 0)
				continue;
			lead = 1;
		}
		if (!best || lead < best_lead) {
			best = s;
			best_lead = lead;
			chunk = c;
		}
	}
	if (best)
		best->busy = 1;
	mx_unlock(&g.mx);
	if (!best)
		return 0;
	stream_read_chunk(best, (uint32_t)chunk);
	mx_lock(&g.mx);
	best->busy = 0;
	if (!best->loaded[chunk]) {
		best->loaded[chunk] = 1;
		best->nloaded++;
	}
	if (best->want == chunk)
		best->want = (chunk + 1) % (int)best->nchunks;
	mx_unlock(&g.mx);
	return 1;
}

static void io_loop(void)
{
	load_resident();
	for (;;) {
		int did = io_step();
		if (!did)
			did = bake_step();
		if (!did)
			sleep_ms(5);
	}
}

#ifdef __vita__
static int io_thread(SceSize args, void *argp)
{
	(void)args;
	(void)argp;
	io_loop();
	return 0;
}
#elif defined(_WIN32)
static DWORD WINAPI io_thread(LPVOID p)
{
	(void)p;
	io_loop();
	return 0;
}
#else
static void *io_thread(void *p)
{
	(void)p;
	io_loop();
	return NULL;
}
#endif

void audio_start_io_thread(int cpu_mask)
{
	if (!g.ok)
		return;
#ifdef __vita__
	SceUID th = sceKernelCreateThread("pt_soundio", io_thread, 0x10000100, 0x4000, 0, cpu_mask, NULL);
	if (th >= 0)
		sceKernelStartThread(th, 0, NULL);
#elif defined(_WIN32)
	(void)cpu_mask;
	CreateThread(NULL, 0, io_thread, NULL, 0, NULL);
#else
	(void)cpu_mask;
	pthread_t t;
	pthread_create(&t, NULL, io_thread, NULL);
#endif
}

/* tools: everything read on demand inside the mixer, no threads */
void audio_set_bake_dump(const char *dir)
{
	snprintf(g.bake_dump, sizeof g.bake_dump, "%s", dir ? dir : "");
}

void audio_set_offline(void)
{
	g.offline = 1;
	if (g.ok && !g.res_ready)
		load_resident();
}

void audio_shutdown(void)
{
	g.ok = 0;
}

/* ------------------------------------------------------------------ API */

/* Locks for a call from the game; times the calls that had to wait (the [sound] line). */
static void api_lock(void)
{
	if (mx_trylock(&g.mx)) {
		g.st_calls++;
		return;
	}
	uint64_t t0 = now_us();
	__atomic_add_fetch(&g.api_waiting, 1, __ATOMIC_SEQ_CST);
	mx_lock(&g.mx);
	__atomic_sub_fetch(&g.api_waiting, 1, __ATOMIC_SEQ_CST);
	uint32_t w = (uint32_t)(now_us() - t0);
	g.st_wait_us += w;
	if (w > g.st_wait_max)
		g.st_wait_max = w;
	g.st_calls++;
	g.st_waits++;
}

int audio_event_find(const char *path)
{
	if (!g.ok || !path)
		return -1;
	uint32_t h = hash_str(path) & (uint32_t)(g.hash_n - 1);
	while (g.hash[h] >= 0) {
		const char *a = str_at(g.ev[g.hash[h]].path), *b = path;
		while (*a && (*a == *b || ((*a | 32) == (*b | 32) && ((*a | 32) >= 'a' && (*a | 32) <= 'z')))) {
			a++;
			b++;
		}
		if (!*a && !*b)
			return g.hash[h];
		h = (h + 1) & (uint32_t)(g.hash_n - 1);
	}
	return -1;
}

int audio_event_length_ms(int ev)
{
	if (!g.ok || ev < 0 || ev >= g.nev)
		return 0;
	return (int)g.ev[ev].length;
}

uint32_t audio_create(int ev)
{
	if (!g.ok || ev < 0 || ev >= g.nev)
		return 0;
	api_lock();
	uint32_t h = 0;
	for (int s = 0; s < MAX_INST; s++) {
		Inst *in = &g.in[s];
		if (in->state != ST_FREE)
			continue;
		uint32_t gen = in->gen;
		memset(in, 0, sizeof *in);
		in->gen = gen;
		in->state = ST_CREATED;
		in->ev = ev;
		for (int p = 0; p < g.nparm; p++)
			in->pv[p] = in->pt[p] = g.parm[p].def;
		in->x = g.lx;
		in->y = g.ly;
		h = ((uint32_t)s + 1) | (gen << 12);
		break;
	}
	mx_unlock(&g.mx);
	static int warned;
	if (!h && !warned) {
		warned = 1;
		fprintf(stderr, "[sound] no instance left for %s: new sounds stay silent\n", str_at(g.ev[ev].path));
	}
	return h;
}

void audio_start(uint32_t h)
{
	if (!g.ok)
		return;
	api_lock();
	Inst *in = inst_get(h);
	if (in) {
		int slot = (int)(in - g.in);
		if (g.trace)
			fprintf(stderr, "[sound] start %s\n", str_at(g.ev[in->ev].path));
		inst_kill_voices(slot);
		memset(in->trig, 0, sizeof in->trig);
		in->pos = 0;
		in->arrived = 0;
		in->state = ST_PLAYING;
		in->pre_n = 0;
		in->pre_done = 0;
		if (in->fx)
			fx_roll(in);
		const EvDetune *dt = g.evdet[in->ev];
		for (int k = 0; dt && k < dt->n; k++)
			in->det_st[k] = det_roll(dt->fx[k]);
		uint32_t at = g.ev_attack[in->ev];
		in->env = at ? 0.0f : 1.0f;
		in->env_step = at ? 1.0f / (float)at : 0.0f;
		/* FMOD Studio runs the calls of a frame together at its update; a start here began at
		 * once, and the mixer, let in between two calls, could play a block with the
		 * parameters of the instance's last play: pizzatime reused after a Lap 2 kept state
		 * 2 until the game's state 0 a call later, which was enough to take its jump to the
		 * Lap 2 music (5 s crossfade, then a loop). So a start waits for the game's
		 * fmod_update, once the game has shown it calls it. */
		in->hold = g.updates > 0;
	}
	mx_unlock(&g.mx);
}

/* the game's fmod_update (once a frame, end step): starts made since the last one begin */
void audio_update(void)
{
	if (!g.ok)
		return;
	api_lock();
	g.updates++;
	for (int s = 0; s < MAX_INST; s++)
		g.in[s].hold = 0;
	mx_unlock(&g.mx);
}

void audio_stop(uint32_t h, int immediate)
{
	if (!g.ok)
		return;
	/* the game stops dozens of events a frame that are not playing: without the lock (only
	 * this thread starts an instance; the mixer only moves one on to stopped and free) */
	Inst *pk = inst_get(h);
	if (!pk || pk->state == ST_STOPPED)
		return;
	api_lock();
	Inst *in = inst_get(h);
	if (in && (in->state == ST_PLAYING || in->state == ST_STOPPING)) {
		uint32_t rel = g.ev_release[in->ev];
		if (immediate || in->paused) {
			inst_kill_voices((int)(in - g.in));
			in->state = ST_STOPPED;
		} else if (in->state == ST_PLAYING) {
			if (!rel)
				rel = 240;   /* 5 ms, no click */
			in->state = ST_STOPPING;
			in->env_step = -(in->env > 0 ? in->env : 1.0f) / (float)rel;
		}
	} else if (in && in->state == ST_CREATED)
		in->state = ST_STOPPED;
	mx_unlock(&g.mx);
}

void audio_release(uint32_t h)
{
	if (!g.ok)
		return;
	api_lock();
	Inst *in = inst_get(h);
	if (in) {
		in->released = 1;
		if (in->state == ST_CREATED || in->state == ST_STOPPED)
			inst_free((int)(in - g.in));
	}
	mx_unlock(&g.mx);
}

int audio_is_playing(uint32_t h)
{
	if (!g.ok)
		return 0;
	/* a read of one state, without the lock: the mixer can change it right after anyway */
	Inst *in = inst_get(h);
	return in && (in->state == ST_PLAYING || in->state == ST_STOPPING);
}

void audio_set_paused(uint32_t h, int paused)
{
	if (!g.ok)
		return;
	api_lock();
	Inst *in = inst_get(h);
	if (in)
		in->paused = paused != 0;
	mx_unlock(&g.mx);
}

int audio_get_paused(uint32_t h)
{
	if (!g.ok)
		return 0;
	api_lock();
	Inst *in = inst_get(h);
	int r = in ? in->paused : 0;
	mx_unlock(&g.mx);
	return r;
}

void audio_set_paused_all(int paused)
{
	if (!g.ok)
		return;
	api_lock();
	for (int s = 0; s < MAX_INST; s++)
		if (g.in[s].state != ST_FREE)
			g.in[s].paused = paused != 0;
	mx_unlock(&g.mx);
}

static int param_find(const char *name)
{
	for (int p = 0; p < g.nparm; p++)
		if (strcmp(str_at(g.parm[p].name), name) == 0)
			return p;
	return -1;
}

static float clampp(int p, float v)
{
	if (v < g.parm[p].min)
		return g.parm[p].min;
	if (v > g.parm[p].max)
		return g.parm[p].max;
	return v;
}

static float seek_step(float cur, float tgt, float step)
{
	return cur < tgt ? (tgt - cur > step ? cur + step : tgt) : (cur - tgt > step ? cur - step : tgt);
}

/* parameter seek (FMOD's seek speed): a value set while playing moves to its target at the
 * parameter's speed (pillarfade 0.6/s, so the pillar room's music fades in and out over ~1.7 s) */
static void params_seek(int n)
{
	float dt = (float)n / AUDIO_RATE;
	for (int k = 0; k < g.nseekp; k++) {
		int p = g.seekp[k];
		float step = g.pseek[p] * dt;
		if (g.parm[p].flags & PARAM_GLOBAL) {
			if (g.gval[p] != g.gtgt[p])
				g.gval[p] = seek_step(g.gval[p], g.gtgt[p], step);
			continue;
		}
		for (int s = 0; s < MAX_INST; s++) {
			Inst *in = &g.in[s];
			if (in->state != ST_FREE && in->pv[p] != in->pt[p])
				in->pv[p] = seek_step(in->pv[p], in->pt[p], step);
		}
	}
}

static int param_seeks(int p)
{
	return p < g.npseek && g.pseek[p] > 0;
}

int audio_set_param(uint32_t h, const char *name, float v, int ignore_seek)
{
	if (!g.ok)
		return 0;
	int p = param_find(name);
	if (p < 0)
		return 0;
	api_lock();
	Inst *in = inst_get(h);
	if (in) {
		if (g.trace && in->pt[p] != clampp(p, v))
			fprintf(stderr, "[sound] param %s of %s = %g\n", name, str_at(g.ev[in->ev].path), v);
		in->pt[p] = clampp(p, v);
		/* FMOD: before the event plays (and with ignoreseekspeed) the value is set at once */
		int playing = (in->state == ST_PLAYING || in->state == ST_STOPPING) && !in->hold;
		if (ignore_seek || !playing || !param_seeks(p))
			in->pv[p] = in->pt[p];
	}
	mx_unlock(&g.mx);
	return in != NULL;
}

float audio_get_param(uint32_t h, const char *name)
{
	if (!g.ok)
		return 0;
	int p = param_find(name);
	if (p < 0)
		return 0;
	api_lock();
	Inst *in = inst_get(h);
	float r = in ? in->pt[p] : 0;
	mx_unlock(&g.mx);
	return r;
}

void audio_set_3d(uint32_t h, float x, float y)
{
	if (!g.ok)
		return;
	/* without the lock (called for every playing sound every frame): two aligned float stores
	 * the mixer reads whole; a slot the mixer frees meanwhile gets its position reset by the
	 * next create, which only this thread does */
	Inst *in = inst_get(h);
	if (in) {
		in->x = x;
		in->y = y;
	}
}

void audio_set_timeline_ms(uint32_t h, int ms)
{
	if (!g.ok)
		return;
	api_lock();
	Inst *in = inst_get(h);
	if (in) {
		int slot = (int)(in - g.in);
		inst_kill_voices(slot);
		memset(in->trig, 0, sizeof in->trig);
		in->pos = ms > 0 ? (uint32_t)ms * (AUDIO_RATE / 1000) : 0;
		in->arrived = in->pos;
		in->xtlen = 0;
	}
	mx_unlock(&g.mx);
}

int audio_get_timeline_ms(uint32_t h)
{
	if (!g.ok)
		return 0;
	api_lock();
	Inst *in = inst_get(h);
	int r = in ? (int)(in->pos / (AUDIO_RATE / 1000)) : 0;
	mx_unlock(&g.mx);
	return r;
}

void audio_set_global(const char *name, float v, int ignore_seek)
{
	if (!g.ok)
		return;
	int p = param_find(name);
	if (p < 0)
		return;
	api_lock();
	if (g.trace && g.gtgt[p] != clampp(p, v))
		fprintf(stderr, "[sound] global %s = %g\n", name, v);
	g.gtgt[p] = clampp(p, v);
	if (ignore_seek || !param_seeks(p))
		g.gval[p] = g.gtgt[p];
	mx_unlock(&g.mx);
}

float audio_get_global(const char *name)
{
	if (!g.ok)
		return 0;
	int p = param_find(name);
	return p < 0 ? 0 : g.gtgt[p];
}

void audio_set_listener(float x, float y)
{
	if (!g.ok)
		return;
	api_lock();
	g.lx = x;
	g.ly = y;
	mx_unlock(&g.mx);
}

void audio_oneshot(int ev, int has_pos, float x, float y)
{
	uint32_t h = audio_create(ev);
	if (!h)
		return;
	if (has_pos)
		audio_set_3d(h, x, y);
	audio_start(h);
	audio_release(h);
}

/* ------------------------------------------------------------------ tools */

int audio_debug_wave_count(void) { return g.ok ? g.nwave : 0; }

int audio_debug_decode(int wave, uint32_t start, float *out, int frames)
{
	if (!g.ok || wave < 0 || wave >= g.nwave)
		return 0;
	Voice v;
	memset(&v, 0, sizeof v);
	const SWave *w = &g.wave[wave];
	static float dbg_fifo[2][FIFO_N];
	v.fq[0] = dbg_fifo[0];
	v.fq[1] = dbg_fifo[1];
	v.wave = (uint32_t)wave;
	v.dec = vv_new(g.tmpl[w->setup][w->channels]);
	if (!v.dec)
		return 0;
	if (!w->resident)
		v.st = stream_get((uint32_t)wave, 0);
	voice_seek(&v, start);
	int got = 0, waiting = 0;
	while (got < frames && !v.ended) {
		int k = frames - got > BLOCK ? BLOCK : frames - got;
		int m = dec_pull(&v, tmpL, tmpR, k, &waiting);
		for (int i = 0; i < m; i++) {
			out[2 * (got + i)] = tmpL[i];
			out[2 * (got + i) + 1] = tmpR[i];
		}
		got += m;
		if (!m)
			break;
	}
	vv_free(v.dec);
	if (v.st)
		v.st->refs--;
	return got;
}
