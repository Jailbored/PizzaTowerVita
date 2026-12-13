/* Frame profiler, see prof.h. All times are wall-clock microseconds from plat_time_us(). */
#include "prof.h"
#include "builtins.h"
#include "gm.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

bool g_prof_on;
int g_prof_interval = 300;
/* profile one report window in this many; the others run without the profiler's cost (two
 * clock reads per script and builtin call, ~2400 calls a frame in a busy room), so the [perf]
 * lines show the game's own speed and, next to them, how much the profiler adds */
int g_prof_duty = 1;
static int off_left;

extern VM *g_vm_for_log;

static const char *stage_names[PS_COUNT] = {
	"begin step", "alarms", "step", "motion", "collision", "end step",
	"animate+layers+particles", "draw (render_frame)", "reap", "room change", "outside game_frame",
};

static uint64_t stage_us[PS_COUNT];
/* per stage: self time in game scripts, in builtins, and GL submission; the rest is runtime */
static uint64_t st_script[PS_COUNT], st_builtin[PS_COUNT], st_gl[PS_COUNT];
static const char *zone_names[PZ_COUNT] = { "draw lists (build+sort)", "bg/tile/asset layers", " of which bg layers", " of which tile layers",
                                               " of which asset layers", "batch flush (CPU)", "GL state calls",
                                               " flush: pending fills", " flush: GL setup",
                                               "collision calls (all)", " col: candidate search", " col: shape tests",
                                               "[perf] log lines", " col: moved-instance updates" };
static uint64_t zone_us[PZ_COUNT], zone_t0[PZ_COUNT];
static int cur_stage = PS_OUTSIDE;
static uint64_t stage_t0;

typedef struct { uint64_t self, total; uint32_t calls; } Acc;
static Acc *acc;          /* [ncode + nbuiltin] */
static int nacc, ncode_acc;

typedef struct { int id; uint64_t t0, child; } Ent;
static Ent stack[1024];
static int depth;

static uint64_t gfx_us, gfx_t0, swap_us, swap_t0, verts, batches;
uint64_t g_prof_col_calls, g_prof_col_cand, g_prof_col_bbox, g_prof_col_pix;
static int frames;
static uint64_t frame_t0, frame_us_total, frame_us_max;

/* sampling mode state: written by the game thread, read by the sampler */
bool g_prof_sample;
static volatile int s_depth, s_stage = PS_OUTSIDE, s_zone = -1, s_gl, s_swap;
static int s_zone_outer[PZ_COUNT], s_zone_n[PZ_COUNT];   /* zones nest (a flush inside a flush) */
static volatile int s_stack[1024];
static uint32_t *volatile samp_self, *volatile samp_total;   /* [nacc] */
static volatile uint32_t samp_stage[PS_COUNT], samp_script[PS_COUNT], samp_builtin[PS_COUNT], samp_gl[PS_COUNT],
	samp_zone[PZ_COUNT], samp_swap, samp_n;
void prof_sample_thread_start(void);   /* prof_thread.c */

/* slow frames: the sampler keeps this frame's samples apart and, when the game thread has
 * finished the frame (s_frame_seq moves on), adds them to the slow (> SLOW_US) or normal set */
static uint32_t SLOW_US = 20000;   /* PT_SLOW_US to change (tests on PC) */
#define FR_IDS 512
static volatile uint32_t s_frame_seq, s_frame_us;
typedef struct {
	uint32_t frames, n, swap, gl, stage[PS_COUNT], zone[PZ_COUNT];
	uint64_t us;
	uint32_t *self;   /* [nacc] */
} SampSet;
static SampSet fr, slow, norm;   /* fr: this frame (self unused: fr_ids instead) */
static int fr_ids[FR_IDS], fr_nids;
static uint32_t fr_seq;
static volatile int slow_reset;   /* set by the report, done by the sampler */

/* collision time by (innermost calling script, target), measured on the game thread with
 * the clock, split into slow and other frames like the samples */
#define CK_N 512
typedef struct {
	int caller, target;
	uint32_t fr_us, fr_calls;
	uint64_t fr_pix;
	uint64_t s_us, n_us, s_pix, n_pix;
	uint32_t s_calls, n_calls;
} ColKey;
static ColKey ck[CK_N];
static int ck_used[CK_N], nck;
static uint32_t ck_slow_frames, ck_norm_frames;
static uint64_t ck_pix0;

uint64_t prof_col_begin(void)
{
	ck_pix0 = g_prof_col_pix;
	return plat_time_us();
}

void prof_col_end(uint64_t token, int key)
{
	uint32_t us = (uint32_t)(plat_time_us() - token);
	int caller = -1;
	for (int i = (depth < 1024 ? depth : 1024) - 1; i >= 0; i--)
		if (s_stack[i] < PROF_BUILTIN) {
			caller = s_stack[i];
			break;
		}
	uint32_t h = ((uint32_t)caller * 2654435761u ^ (uint32_t)(key + 8) * 40503u) & (CK_N - 1);
	for (int k = 0; k < CK_N; k++, h = (h + 1) & (CK_N - 1)) {
		ColKey *c = &ck[h];
		if (c->caller == caller && c->target == key && (c->fr_calls || c->s_calls || c->n_calls || c->fr_us)) {
			c->fr_us += us, c->fr_calls++, c->fr_pix += g_prof_col_pix - ck_pix0;
			return;
		}
		if (!c->fr_calls && !c->s_calls && !c->n_calls && !c->fr_us) {
			if (nck >= CK_N - 1)
				return;   /* full: dropped */
			c->caller = caller, c->target = key;
			c->fr_us = us, c->fr_calls = 1, c->fr_pix = g_prof_col_pix - ck_pix0;
			ck_used[nck++] = (int)h;
			return;
		}
	}
}

/* instances alive at the end of each frame (all, and those that are active), slow frames
 * against the others: does a crowded room explain the slow frames? */
static uint64_t ck_inst_slow, ck_inst_norm, ck_act_slow, ck_act_norm;

static void ck_fold(bool is_slow)
{
	unsigned ni = 0, na = 0;
	if (g_vm_for_log)
		for (Instance *in = g_vm_for_log->instances; in; in = in->next_all)
			if (!in->destroyed) {
				ni++;
				na += in->active;
			}
	if (is_slow)
		ck_slow_frames++, ck_inst_slow += ni, ck_act_slow += na;
	else
		ck_norm_frames++, ck_inst_norm += ni, ck_act_norm += na;
	for (int i = 0; i < nck; i++) {
		ColKey *c = &ck[ck_used[i]];
		if (is_slow)
			c->s_us += c->fr_us, c->s_calls += c->fr_calls, c->s_pix += c->fr_pix;
		else
			c->n_us += c->fr_us, c->n_calls += c->fr_calls, c->n_pix += c->fr_pix;
		c->fr_us = c->fr_calls = 0;
		c->fr_pix = 0;
	}
}

static const char *id_name(int s);
static int slot(int id);

static void ck_report(void)
{
	if (!nck || !ck_slow_frames || !ck_norm_frames)
		goto reset;
	double fs = ck_slow_frames, fn = ck_norm_frames;
	fprintf(stderr, "[prof] instances per frame: slow frames %.0f (%.0f active) vs others %.0f (%.0f active)\n",
	        ck_inst_slow / fs, ck_act_slow / fs, ck_inst_norm / fn, ck_act_norm / fn);
	for (int shown = 0; shown < 12; shown++) {
		int best = -1;
		double bx = 0.005;
		for (int i = 0; i < nck; i++) {
			ColKey *c = &ck[ck_used[i]];
			if (c->caller == -99)
				continue;
			double x = c->s_us / 1000.0 / fs - c->n_us / 1000.0 / fn;
			if (x > bx)
				bx = x, best = i;
		}
		if (best < 0)
			break;
		if (shown == 0)
			fprintf(stderr, "[prof] collision by caller and target, slow frames vs others (ms per frame, calls, pixel tests):\n");
		ColKey *c = &ck[ck_used[best]];
		VM *vm = g_vm_for_log;
		int sl = c->caller >= 0 ? slot(c->caller) : -1;
		const char *tn = c->target >= 0 && vm && c->target < vm->data->nobjects ? vm->data->objects[c->target].name
		               : c->target == -3 ? "all" : c->target == -2 ? "(an instance)" : "(other)";
		fprintf(stderr, "[prof] col  %+6.3f ms (%.3f vs %.3f; %.1f vs %.1f calls; %.0f vs %.0f px)  %s -> %s\n", bx,
		        c->s_us / 1000.0 / fs, c->n_us / 1000.0 / fn, c->s_calls / fs, c->n_calls / fn, c->s_pix / fs,
		        c->n_pix / fn, sl >= 0 ? id_name(sl) : "(no script)", tn);
		c->caller = -99;   /* shown; the reset below clears it */
	}
reset:
	memset(ck, 0, sizeof ck);
	nck = 0;
	ck_slow_frames = ck_norm_frames = 0;
	ck_inst_slow = ck_inst_norm = ck_act_slow = ck_act_norm = 0;
}

static void set_add_frame(SampSet *d, uint32_t us)
{
	d->frames++;
	d->us += us;
	d->n += fr.n, d->swap += fr.swap, d->gl += fr.gl;
	for (int i = 0; i < PS_COUNT; i++)
		d->stage[i] += fr.stage[i];
	for (int i = 0; i < PZ_COUNT; i++)
		d->zone[i] += fr.zone[i];
	if (d->self)
		for (int i = 0; i < fr_nids; i++)
			d->self[fr_ids[i]]++;
}

static void set_clear(SampSet *d)
{
	uint32_t *self = d->self;
	memset(d, 0, sizeof *d);
	d->self = self;
}

static void ensure(void)
{
	if (acc || !g_vm_for_log)
		return;
	ncode_acc = g_vm_for_log->data->ncode;
	int nb = 0;
	while (builtin_get(nb))
		nb++;
	nacc = ncode_acc + nb;
	acc = calloc(nacc, sizeof(Acc));
	if (g_prof_sample) {
		slow.self = calloc(nacc, sizeof(uint32_t));
		norm.self = calloc(nacc, sizeof(uint32_t));
		samp_total = calloc(nacc, sizeof(uint32_t));
		samp_self = calloc(nacc, sizeof(uint32_t));
	}
}

static int slot(int id)
{
	if (id >= PROF_BUILTIN)
		id = ncode_acc + (id - PROF_BUILTIN);
	return (id >= 0 && id < nacc) ? id : -1;
}

void prof_stage(int stage)
{
	if (!g_prof_on)
		return;
	if (g_prof_sample) {
		s_stage = stage;
		cur_stage = stage;
		if (!samp_self)
			ensure();
		return;
	}
	uint64_t now = plat_time_us();
	if (stage_t0)
		stage_us[cur_stage] += now - stage_t0;
	cur_stage = stage;
	stage_t0 = now;
}

void prof_enter(int id)
{
	if (g_prof_sample) {
		if (depth < 1024)
			s_stack[depth] = id;
		s_depth = ++depth;
		return;
	}
	if (depth < (int)(sizeof(stack) / sizeof(stack[0]))) {
		stack[depth].id = id;
		stack[depth].t0 = plat_time_us();
		stack[depth].child = 0;
	}
	depth++;
}

void prof_leave(void)
{
	if (depth <= 0)
		return;
	if (g_prof_sample) {
		s_depth = --depth;
		return;
	}
	depth--;
	if (depth >= (int)(sizeof(stack) / sizeof(stack[0])))
		return;
	ensure();
	Ent *e = &stack[depth];
	uint64_t dt = plat_time_us() - e->t0;
	int s = acc ? slot(e->id) : -1;
	if (s >= 0) {
		/* recursion: count total only at the outermost level of the same id */
		bool outer = true;
		for (int i = 0; i < depth; i++)
			if (stack[i].id == e->id) { outer = false; break; }
		uint64_t self = dt > e->child ? dt - e->child : 0;
		acc[s].self += self;
		if (e->id >= PROF_BUILTIN)
			st_builtin[cur_stage] += self;
		else
			st_script[cur_stage] += self;
		if (outer)
			acc[s].total += dt;
		acc[s].calls++;
	}
	if (depth > 0)
		stack[depth - 1].child += dt;
}

void prof_gfx_begin(void)
{
	if (g_prof_sample) {
		s_gl = 1;
		return;
	}
	gfx_t0 = plat_time_us();
}
void prof_gfx_end(int n)
{
	if (g_prof_sample) {
		s_gl = 0;
		verts += n;
		batches++;
		return;
	}
	uint64_t dt = plat_time_us() - gfx_t0;
	gfx_us += dt;
	st_gl[cur_stage] += dt;
	verts += n;
	batches++;
	/* GL time is not the calling script's own work */
	if (depth > 0 && depth <= (int)(sizeof(stack) / sizeof(stack[0])))
		stack[depth - 1].child += dt;
}
void prof_zone_begin(int z)
{
	if (g_prof_sample) {
		if (s_zone_n[z]++ == 0) {
			s_zone_outer[z] = s_zone;
			s_zone = z;
		}
		return;
	}
	if (g_prof_on)
		zone_t0[z] = plat_time_us();
}
void prof_zone_end(int z)
{
	if (g_prof_sample) {
		if (s_zone_n[z] > 0 && --s_zone_n[z] == 0)
			s_zone = s_zone_outer[z];
		return;
	}
	if (!g_prof_on || !zone_t0[z])
		return;
	uint64_t dt = plat_time_us() - zone_t0[z];
	zone_t0[z] = 0;
	zone_us[z] += dt;
	/* the per-type layer zones sit inside PZ_LAYERS, which already counts their time */
	if (z < PZ_L_BG && depth > 0 && depth <= (int)(sizeof(stack) / sizeof(stack[0])))
		stack[depth - 1].child += dt;
}
void prof_swap_begin(void)
{
	if (g_prof_sample)
		s_swap = 1;
	else
		swap_t0 = plat_time_us();
}
void prof_swap_end(void)
{
	if (g_prof_sample)
		s_swap = 0;
	else
		swap_us += plat_time_us() - swap_t0;
}

static const char *id_name(int s);

/* one sample (the sampler thread): what the game thread is doing right now */
void prof_sample_tick(void)
{
	uint32_t *self = samp_self, *total = samp_total;
	if (!g_prof_sample || !self || !total)
		return;
	if (slow_reset) {
		set_clear(&slow);
		set_clear(&norm);
		if (slow.self)
			memset(slow.self, 0, nacc * sizeof(uint32_t));
		if (norm.self)
			memset(norm.self, 0, nacc * sizeof(uint32_t));
		slow_reset = 0;
	}
	uint32_t seq = s_frame_seq;
	if (seq != fr_seq) {
		if (seq == fr_seq + 1) {   /* one frame ended: file its samples */
			uint32_t us = s_frame_us;
			set_add_frame(us > SLOW_US ? &slow : &norm, us);
		}
		fr_seq = seq;
		set_clear(&fr);
		fr_nids = 0;
	}
	int d = s_depth, st = s_stage, z = s_zone;
	samp_n++;
	fr.n++;
	if (s_swap) {
		samp_swap++;
		fr.swap++;
		return;
	}
	if (st < 0 || st >= PS_COUNT)
		st = PS_OUTSIDE;
	samp_stage[st]++;
	fr.stage[st]++;
	if (s_gl) {
		samp_gl[st]++;
		fr.gl++;
		return;
	}
	if (z >= 0 && z < PZ_COUNT) {
		samp_zone[z]++;
		fr.zone[z]++;
		if (z >= PZ_L_BG && z <= PZ_L_ASSET) {
			samp_zone[PZ_LAYERS]++;
			fr.zone[PZ_LAYERS]++;
		}
		if (z == PZ_FL_PEND || z == PZ_FL_SETUP) {
			samp_zone[PZ_FLUSH]++;
			fr.zone[PZ_FLUSH]++;
		}
		if (z == PZ_COL_CAND || z == PZ_COL_TEST || z == PZ_COL_DRAIN) {
			samp_zone[PZ_COL]++;
			fr.zone[PZ_COL]++;
		}
		return;
	}
	if (d <= 0 || d > 1024)
		return;
	int ids[64], n = 0;
	for (int i = 0; i < d && n < 64; i++) {
		int s = slot(s_stack[i]);
		if (s < 0)
			continue;
		bool seen = false;
		for (int j = 0; j < n; j++)
			if (ids[j] == s) { seen = true; break; }
		if (!seen) {
			ids[n++] = s;
			total[s]++;
		}
	}
	int top = s_stack[d - 1], s = slot(top);
	if (s >= 0) {
		self[s]++;
		if (fr_nids < FR_IDS)
			fr_ids[fr_nids++] = s;
		if (top >= PROF_BUILTIN)
			samp_builtin[st]++;
		else
			samp_script[st]++;
	}
}

bool g_prof_col;

void prof_sample_start(void)
{
	g_prof_sample = true;
	g_prof_on = true;
	if (getenv("PT_PROF_COL"))
		g_prof_col = true;
	if (getenv("PT_SLOW_US"))
		SLOW_US = (uint32_t)atoi(getenv("PT_SLOW_US"));
	g_prof_duty = 1;
	prof_sample_thread_start();
}

static int cmp_samp(const void *a, const void *b)
{
	uint32_t x = samp_self[*(const int *)a], y = samp_self[*(const int *)b];
	return x < y ? 1 : x > y ? -1 : 0;
}

static void sample_report(void)
{
	VM *vm = g_vm_for_log;
	double per = frame_us_total / 1000.0 / frames;   /* ms a frame, present included */
	uint32_t n = samp_n ? samp_n : 1;
	double k = per / n;                                /* ms a frame per sample */
	fprintf(stderr, "[prof] ---- %d frames in %s: %.2f ms/frame avg, %.2f max (sampled, %u samples) ----\n", frames,
	        vm && vm->room >= 0 ? vm->data->rooms[vm->room].name : "?", per, frame_us_max / 1000.0, samp_n);
	for (int i = 0; i < PS_COUNT; i++)
		if (samp_stage[i])
			fprintf(stderr, "[prof] stage %-26s %6.2f ms (scripts %.2f, builtins %.2f, GL %.2f, runtime %.2f)\n",
			        stage_names[i], samp_stage[i] * k, samp_script[i] * k, samp_builtin[i] * k, samp_gl[i] * k,
			        ((double)samp_stage[i] - samp_script[i] - samp_builtin[i] - samp_gl[i]) * k);
	for (int i = 0; i < PZ_COUNT; i++)
		if (samp_zone[i])
			fprintf(stderr, "[prof] runtime zone %-26s %6.2f ms\n", zone_names[i], samp_zone[i] * k);
	fprintf(stderr, "[prof] present (swap) %.2f ms; %.0f batches, %.0f verts/frame\n", samp_swap * k,
	        (double)batches / frames, (double)verts / frames);
	fprintf(stderr, "[prof] collision: %.0f calls, %.0f candidates, %.0f bbox overlaps, %.0f pixel tests per frame\n",
	        (double)g_prof_col_calls / frames, (double)g_prof_col_cand / frames, (double)g_prof_col_bbox / frames,
	        (double)g_prof_col_pix / frames);
	g_prof_col_calls = g_prof_col_cand = g_prof_col_bbox = g_prof_col_pix = 0;
	{
		extern unsigned long long g_colmemo_hits, g_colmemo_misses;
		static unsigned long long h0, m0;
		fprintf(stderr, "[prof] collision memo: %.0f hits, %.0f misses per frame\n",
		        (double)(g_colmemo_hits - h0) / frames, (double)(g_colmemo_misses - m0) / frames);
		h0 = g_colmemo_hits, m0 = g_colmemo_misses;
	}
	{
		/* every activation change (and room change) throws away the instance lists and the
		 * collision grids: they are rebuilt on their next use */
		extern unsigned g_inst_gen;
		static unsigned g0;
		fprintf(stderr, "[prof] instance lists invalidated %.2f times per frame\n", (double)(g_inst_gen - g0) / frames);
		g0 = g_inst_gen;
	}
	int *ord = malloc(nacc * sizeof(int));
	int m = 0;
	for (int i = 0; i < nacc; i++)
		if (samp_self[i] || samp_total[i])
			ord[m++] = i;
	qsort(ord, m, sizeof(int), cmp_samp);
	for (int i = 0; i < m && i < 30; i++)
		fprintf(stderr, "[prof] %6.3f ms self %6.3f total  %s\n", samp_self[ord[i]] * k, samp_total[ord[i]] * k,
		        id_name(ord[i]));
	free(ord);
	if (slow.frames && norm.frames && slow.n && norm.n) {
		/* ms per frame of each part, slow frames against the others (samples are equally
		 * spaced in time, so a sample is worth its set's measured time / its sample count) */
		double ks = slow.us / 1000.0 / slow.n / slow.frames, kn = norm.us / 1000.0 / norm.n / norm.frames;
		fprintf(stderr, "[prof] slow frames (> %.1f ms): %u of %u, %.2f ms avg (others %.2f ms); per frame, slow vs others:\n",
		        SLOW_US / 1000.0, slow.frames, slow.frames + norm.frames, slow.us / 1000.0 / slow.frames,
		        norm.us / 1000.0 / norm.frames);
		fprintf(stderr, "[prof] slow   present %.2f vs %.2f, GL %.2f vs %.2f\n", slow.swap * ks, norm.swap * kn,
		        slow.gl * ks, norm.gl * kn);
		for (int i = 0; i < PS_COUNT; i++)
			if (slow.stage[i] || norm.stage[i])
				fprintf(stderr, "[prof] slow   stage %-26s %6.2f vs %6.2f\n", stage_names[i], slow.stage[i] * ks,
				        norm.stage[i] * kn);
		for (int i = 0; i < PZ_COUNT; i++)
			if (slow.zone[i] || norm.zone[i])
				fprintf(stderr, "[prof] slow   zone %-27s %6.2f vs %6.2f\n", zone_names[i], slow.zone[i] * ks,
				        norm.zone[i] * kn);
		/* the functions with the most extra time in slow frames */
		enum { TOPN = 15 };
		int top[TOPN], nt = 0;
		double tv[TOPN];
		for (int i = 0; i < nacc; i++) {
			if (!slow.self[i])
				continue;
			double x = slow.self[i] * ks - norm.self[i] * kn;
			int j;
			if (nt < TOPN)
				j = nt++;
			else if (x <= tv[TOPN - 1])
				continue;
			else
				j = TOPN - 1;
			while (j > 0 && tv[j - 1] < x) {
				tv[j] = tv[j - 1], top[j] = top[j - 1];
				j--;
			}
			tv[j] = x, top[j] = i;
		}
		for (int i = 0; i < nt; i++)
			fprintf(stderr, "[prof] slow   %+6.3f ms extra (%.3f vs %.3f)  %s\n", tv[i], slow.self[top[i]] * ks,
			        norm.self[top[i]] * kn, id_name(top[i]));
	}
	if (g_prof_col)
		ck_report();
	slow_reset = 1;
	memset((void *)samp_self, 0, nacc * sizeof(uint32_t));
	memset((void *)samp_total, 0, nacc * sizeof(uint32_t));
	memset((void *)samp_stage, 0, sizeof(samp_stage));
	memset((void *)samp_script, 0, sizeof(samp_script));
	memset((void *)samp_builtin, 0, sizeof(samp_builtin));
	memset((void *)samp_gl, 0, sizeof(samp_gl));
	memset((void *)samp_zone, 0, sizeof(samp_zone));
	samp_swap = samp_n = 0;
	verts = batches = 0;
	frames = 0;
	frame_us_total = frame_us_max = 0;
	fflush(stderr);
}

static int cmp_self(const void *a, const void *b)
{
	uint64_t x = acc[*(const int *)a].self, y = acc[*(const int *)b].self;
	return x < y ? 1 : x > y ? -1 : 0;
}

static const char *id_name(int s)
{
	if (s < ncode_acc)
		return g_vm_for_log->data->code[s].name;
	const Builtin *b = builtin_get(s - ncode_acc);
	return b ? b->name : "?";
}

void prof_frame_end(void)
{
	if (off_left > 0) {
		if (--off_left == 0) {
			g_prof_on = true;
			frame_t0 = stage_t0 = 0;
			depth = 0;
		}
		return;
	}
	if (!g_prof_on)
		return;
	prof_stage(PS_OUTSIDE);
	uint64_t now = plat_time_us();
	if (frame_t0) {
		uint64_t f = now - frame_t0;
		frame_us_total += f;
		if (f > frame_us_max)
			frame_us_max = f;
		if (g_prof_sample) {
			if (g_prof_col)
				ck_fold(f > SLOW_US);
			s_frame_us = (uint32_t)f;
			__atomic_store_n(&s_frame_seq, s_frame_seq + 1, __ATOMIC_RELEASE);
		}
	}
	frame_t0 = now;
	if (++frames < g_prof_interval)
		return;
	ensure();
	if (g_prof_sample) {
		if (samp_self)
			sample_report();
		else
			frames = 0;
		return;
	}
	double k = 1.0 / (1000.0 * frames);   /* us total -> ms per frame */
	VM *vm = g_vm_for_log;
	fprintf(stderr, "[prof] ---- %d frames in %s: %.2f ms/frame avg, %.2f max ----\n", frames,
	        vm && vm->room >= 0 ? vm->data->rooms[vm->room].name : "?", frame_us_total * k,
	        frame_us_max / 1000.0);
	for (int i = 0; i < PS_COUNT; i++)
		if (stage_us[i])
			fprintf(stderr, "[prof] stage %-26s %6.2f ms (scripts %.2f, builtins %.2f, GL %.2f, runtime %.2f)\n",
			        stage_names[i], stage_us[i] * k, st_script[i] * k, st_builtin[i] * k, st_gl[i] * k,
			        ((double)stage_us[i] - st_script[i] - st_builtin[i] - st_gl[i]) * k);
	for (int i = 0; i < PZ_COUNT; i++)
		if (zone_us[i])
			fprintf(stderr, "[prof] runtime zone %-26s %6.2f ms\n", zone_names[i], zone_us[i] * k);
	fprintf(stderr, "[prof] GL submit %.2f ms (%.0f batches, %.0f verts/frame), present %.2f ms\n",
	        gfx_us * k, (double)batches / frames, (double)verts / frames, swap_us * k);
	fprintf(stderr, "[prof] collision: %.0f calls, %.0f candidates, %.0f bbox overlaps, %.0f pixel tests per frame\n",
	        (double)g_prof_col_calls / frames, (double)g_prof_col_cand / frames, (double)g_prof_col_bbox / frames,
	        (double)g_prof_col_pix / frames);
	g_prof_col_calls = g_prof_col_cand = g_prof_col_bbox = g_prof_col_pix = 0;
	if (acc) {
		int *ord = malloc(nacc * sizeof(int));
		int n = 0;
		for (int i = 0; i < nacc; i++)
			if (acc[i].calls)
				ord[n++] = i;
		qsort(ord, n, sizeof(int), cmp_self);
		/* the profiler's own cost: two clock reads per timed call (enter, leave) */
		double ncalls = 0;
		for (int i = 0; i < n; i++)
			ncalls += acc[ord[i]].calls;
		uint64_t c0 = plat_time_us();
		for (int i = 0; i < 1000; i++)
			(void)plat_time_us();
		double clk_us = (plat_time_us() - c0) / 1000.0;
		fprintf(stderr, "[prof] %.0f timed calls per frame, clock read %.3f us: profiler overhead ~%.2f ms/frame\n",
		        ncalls / frames, clk_us, ncalls / frames * 2 * clk_us / 1000.0);
		static int topn = -1;   /* PT_PROF_TOP: how many to list (25) */
		if (topn < 0)
			topn = getenv("PT_PROF_TOP") ? atoi(getenv("PT_PROF_TOP")) : 25;
		for (int i = 0; i < n && i < topn; i++) {
			Acc *a = &acc[ord[i]];
			fprintf(stderr, "[prof] %6.3f ms self %6.3f total %7.1f calls  %s\n", a->self * k,
			        a->total * k, (double)a->calls / frames, id_name(ord[i]));
		}
		free(ord);
		memset(acc, 0, nacc * sizeof(Acc));
	}
	fflush(stderr);
	memset(stage_us, 0, sizeof(stage_us));
	memset(st_script, 0, sizeof(st_script));
	memset(st_builtin, 0, sizeof(st_builtin));
	memset(st_gl, 0, sizeof(st_gl));
	memset(zone_us, 0, sizeof(zone_us));
	gfx_us = swap_us = verts = batches = 0;
	frames = 0;
	frame_us_total = frame_us_max = 0;
	if (g_prof_duty > 1) {
		g_prof_on = false;
		off_left = g_prof_interval * (g_prof_duty - 1);
		fprintf(stderr, "[prof] off for the next %d frames\n", off_left);
	}
}
