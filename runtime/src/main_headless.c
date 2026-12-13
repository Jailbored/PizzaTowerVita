/* Headless runner: loads data.win, runs the game for N frames with no
 * window, and reports what happened. Used to bring the interpreter up.
 *
 * usage: ptheadless <game dir> [--frames N] [--save DIR] [--trace]
 *                   [--key CODE@FRAME[+HOLD]]... [--pad GP_BUTTON@FRAME[+HOLD]]...
 * CODE is a GameMaker virtual key code (13 = enter, 90 = Z, 37-40 = arrows).
 */
#include "builtins.h"
#include "prof.h"
#include "testact.h"

#include <time.h>

uint8_t *bz2_decompress(const uint8_t *in, size_t len, size_t hint, size_t *out_len);

static void watch_print(VM *vm, int frame, int obj, const char *vars)
{
	int get = builtin_lookup("variable_instance_get"), str = builtin_lookup("string");
	for (Instance *in = vm->instances; in; in = in->next_all) {
		if (in->destroyed || !obj_is_child(vm, in->object_index, obj))
			continue;
		fprintf(stderr, "[watch] f%d %d", frame, in->id);
		char buf[1024];
		snprintf(buf, sizeof buf, "%s", vars);
		for (char *v = strtok(buf, ","); v; v = strtok(NULL, ",")) {
			RValue a[2] = { rv_real(in->id), rv_str(v) }, r = rv_undef(), s = rv_undef();
			builtin_call(vm, get, &r, 2, a);
			builtin_call(vm, str, &s, 1, &r);
			fprintf(stderr, " %s=%s", v, s.kind == VT_STRING ? s.s->text : "?");
			rv_release(a[1]);
			rv_release(r);
			rv_release(s);
		}
		fputc(10, stderr);
	}
}

static void watch_globals(VM *vm, int frame, const char *vars)
{
	int get = builtin_lookup("variable_global_get"), str = builtin_lookup("string");
	fprintf(stderr, "[watch] f%d global", frame);
	char buf[256];
	snprintf(buf, sizeof buf, "%s", vars);
	for (char *v = strtok(buf, ","); v; v = strtok(NULL, ",")) {
		RValue a = rv_str(v), r = rv_undef(), s = rv_undef();
		builtin_call(vm, get, &r, 1, &a);
		builtin_call(vm, str, &s, 1, &r);
		fprintf(stderr, " %s=%s", v, s.kind == VT_STRING ? s.s->text : "?");
		rv_release(a);
		rv_release(r);
		rv_release(s);
	}
	fputc(10, stderr);
}

static GameData *sample_gd;
static const char *sample_name(int c) { return sample_gd->code[c].name; }
void sampler_start(const char *(*names)(int));
void sampler_report(void);
void sampler_crash_handler(void);

int main(int argc, char **argv)
{
	sampler_crash_handler();
	if (argc < 2) {
		fprintf(stderr, "usage: %s <game dir> [--frames N] [--save DIR] [--trace]\n", argv[0]);
		return 1;
	}
	int frames = 120;
	bool trace = false;
	struct { int key, frame, hold; double axis; } keys[64];   /* axis != 0: a stick axis held at that value */
	int nkeys = 0;
	static TestAct acts[TESTACT_MAX];   /* static: 256 of them are too big for a thread stack */
	int nacts = 0;
	snprintf(g_game_dir, sizeof(g_game_dir), "%s", argv[1]);
	snprintf(g_save_dir, sizeof(g_save_dir), "%s", argv[1]);
	for (int i = 2; i < argc; i++) {
		if (strcmp(argv[i], "--frames") == 0 && i + 1 < argc)
			frames = atoi(argv[++i]);
		else if (strcmp(argv[i], "--levelselect") == 0)
			g_lsel_enabled = true;   /* boot into the level select (levelselect.c) */
		else if (strcmp(argv[i], "--save") == 0 && i + 1 < argc)
			snprintf(g_save_dir, sizeof(g_save_dir), "%s", argv[++i]);
		else if (strcmp(argv[i], "--pack") == 0 && i + 1 < argc)
			g_pack_path = argv[++i];
		else if (strcmp(argv[i], "--trace") == 0)
			trace = true;
		else if ((strcmp(argv[i], "--key") == 0 || strcmp(argv[i], "--pad") == 0) && i + 1 < argc && nkeys < 64) {
			int k = 0, f = 0, h = 1;
			sscanf(argv[++i], "%d@%d+%d", &k, &f, &h);
			keys[nkeys].key = k;
			keys[nkeys].axis = 0;
			keys[nkeys].frame = f;
			keys[nkeys].hold = h > 0 ? h : 1;
			nkeys++;
		} else if (strcmp(argv[i], "--axis") == 0 && i + 1 < argc && nkeys < 64) {   /* AXIS:VALUE@FRAME[+HOLD] */
			int k = 0, f = 0, h = 1;
			double v = 0;
			sscanf(argv[++i], "%d:%lf@%d+%d", &k, &v, &f, &h);
			keys[nkeys].key = k;
			keys[nkeys].axis = v;
			keys[nkeys].frame = f;
			keys[nkeys].hold = h > 0 ? h : 1;
			nkeys++;
		} else if (testact_parse(argc, argv, &i, acts, &nacts)) {
		}
	}

	char path[1024];
	snprintf(path, sizeof(path), "%s/data.win", g_game_dir);
	clock_t t0 = clock();
	if (getenv("PT_PROFILE_SAMPLE"))   /* the sampling profiler */
		prof_sample_start();
	if (getenv("PT_PROFILE")) {
		g_prof_on = true;
		if (atoi(getenv("PT_PROFILE")) > 1)
			g_prof_interval = atoi(getenv("PT_PROFILE"));
		if (getenv("PT_PROFILE_DUTY"))   /* profile one window in N, like the Vita (3) */
			g_prof_duty = atoi(getenv("PT_PROFILE_DUTY"));
	}
	if (getenv("PT_TEX_BUDGET"))
		g_tex_budget = (size_t)atoi(getenv("PT_TEX_BUDGET")) << 20;
	if (getenv("PT_TEX_SOFT"))
		g_tex_soft_budget = (size_t)atoi(getenv("PT_TEX_SOFT")) << 20;
	if (getenv("PT_TEX_IDLE"))
		g_tex_idle_frames = (uint32_t)atoi(getenv("PT_TEX_IDLE"));
	GameData *gd = data_load(path);
	if (!gd)
		return 1;
	fprintf(stderr, "loaded %s: %d code, %d vars, %d funcs, %d objects, %d sprites, %d rooms (%.2fs)\n",
		gd->name, gd->ncode, gd->nvars, gd->nfuncs, gd->nobjects, gd->nsprites, gd->nrooms,
		(double)(clock() - t0) / CLOCKS_PER_SEC);

	if (argc > 2 && strcmp(argv[2], "--check-pages") == 0) {
		/* decode every texture page and compare with an optional reference dir
		 * holding raw bzip2 output (page_N.qoi) */
		const char *ref = argc > 3 ? argv[3] : NULL;
		int bad = 0;
		clock_t c0 = clock();
		for (int i = 0; i < gd->npages; i++) {
			TexPage *pg = &gd->pages[i];
			size_t len;
			uint8_t *q = bz2_decompress(gd->file + pg->blob + 12, pg->len - 12, 0, &len);
			if (!q) {
				fprintf(stderr, "page %d: bzip2 failed\n", i);
				bad++;
				continue;
			}
			if (ref) {
				char rp[600];
				snprintf(rp, sizeof(rp), "%s/page_%d.qoi", ref, i);
				FILE *f = fopen(rp, "rb");
				if (f) {
					fseek(f, 0, SEEK_END);
					long n = ftell(f);
					fseek(f, 0, SEEK_SET);
					uint8_t *r = malloc(n);
					fread(r, 1, n, f);
					fclose(f);
					size_t k = 0;
					while (k < len && k < (size_t)n && q[k] == r[k])
						k++;
					if (k != len || (long)len != n)
						fprintf(stderr, "page %d: differs at byte %zu (len %zu vs %ld)\n", i, k, len, n);
					free(r);
				}
			}
			free(q);
		}
		fprintf(stderr, "%d pages, %d failed, %.2fs\n", gd->npages, bad, (double)(clock() - c0) / CLOCKS_PER_SEC);
		return bad != 0;
	}

	int missing = 0;
	for (int i = 0; i < gd->nfuncs; i++)
		if (gd->funcs[i].code < 0 && gd->funcs[i].builtin < 0)
			missing++;
	fprintf(stderr, "functions without an implementation: %d\n", missing);

	rng_seed(1);
	VM *vm = vm_new(gd);
	/* PT_CODE: a code file (pt_code.dll) made by ptconvert --code from this data.win */
	if (getenv("PT_CODE"))
		aot_load(gd, gd->datawin_size, getenv("PT_CODE"));
	extern VM *g_vm_for_log;
	g_vm_for_log = vm;
	vm->trace = trace;
	g_render_enabled = false;   /* nothing is drawn: skip texture decoding */
	t0 = clock();
	game_start(vm);
	fprintf(stderr, "game start done: room %s, %d instances (%.2fs)\n",
		vm->room >= 0 ? gd->rooms[vm->room].name : "?", vm->ninstances,
		(double)(clock() - t0) / CLOCKS_PER_SEC);

	/* PT_WATCH=object:var,var,...  PT_WATCH_EVERY=N prints those variables of
	 * every instance of the object (or a child) every N frames */
	int watch_obj = -1, watch_every = 30;
	char watch_vars[1024] = "x,y";
	if (getenv("PT_WATCH")) {
		char name[1024];
		snprintf(name, sizeof name, "%s", getenv("PT_WATCH"));
		char *colon = strchr(name, ':');
		if (colon) {
			*colon = 0;
			snprintf(watch_vars, sizeof watch_vars, "%s", colon + 1);
		}
		watch_obj = strcmp(name, "global") == 0 ? -2 : data_find_object(gd, name);
		if (getenv("PT_WATCH_EVERY") && atoi(getenv("PT_WATCH_EVERY")) > 0)
			watch_every = atoi(getenv("PT_WATCH_EVERY"));
	}

	for (int k = 0; k < nkeys; k++)
		if (keys[k].key >= 32769)
			input_pad_connect(0, true);

	int last_room = vm->room;
	t0 = clock();
	for (int f = 0; f < frames && !vm->game_end; f++) {
		for (int k = 0; k < nkeys; k++) {
			bool pad = keys[k].key >= 32769;   /* gp_* constants go to gamepad slot 0 */
			if (keys[k].axis != 0) {
				if (f == keys[k].frame)
					input_pad_axis(0, keys[k].key, keys[k].axis);
				if (f == keys[k].frame + keys[k].hold)
					input_pad_axis(0, keys[k].key, 0);
				continue;
			}
			if (f == keys[k].frame)
				pad ? input_pad_button(0, keys[k].key, true) : input_set_key(keys[k].key, true);
			if (f == keys[k].frame + keys[k].hold)
				pad ? input_pad_button(0, keys[k].key, false) : input_set_key(keys[k].key, false);
		}
		testact_frame(vm, f, acts, nacts);
		if (getenv("PT_SAMPLE") && f == atoi(getenv("PT_SAMPLE")))
			sample_gd = gd, sampler_start(sample_name);
		uint64_t spike_t0 = plat_time_us();
		game_frame(vm);
		{
			/* PT_SPIKE_MS=N: print every frame whose game_frame took longer than N ms */
			static double spike_ms = -1;
			if (spike_ms < 0)
				spike_ms = getenv("PT_SPIKE_MS") ? atof(getenv("PT_SPIKE_MS")) : 0;
			double ms = (plat_time_us() - spike_t0) / 1000.0;
			if (spike_ms > 0 && ms > spike_ms)
				fprintf(stderr, "[spike] frame %d in %s: %.2f ms (%d instances)\n", f, gd->rooms[vm->room].name, ms,
				        vm->ninstances);
		}
		prof_frame_end();
		input_end_frame();
		if (watch_obj >= 0 && f % watch_every == 0)
			watch_print(vm, f, watch_obj, watch_vars);
		if (watch_obj == -2 && f % watch_every == 0)
			watch_globals(vm, f, watch_vars);
		if (vm->room != last_room) {
			fprintf(stderr, "frame %d: room -> %s (%d instances)\n", f,
				gd->rooms[vm->room].name, vm->ninstances);
			last_room = vm->room;
		}
	}
	sampler_report();
	if (getenv("PT_DUMP_INSTANCES")) {
		for (Instance *in = vm->instances; in; in = in->next_all)
			if (!in->destroyed)
				fprintf(stderr, "[inst] %d %s%s at %.0f,%.0f\n", in->id, gd->objects[in->object_index].name,
					in->active ? "" : " (inactive)", in->x, in->y);
	}
	double secs = (double)(clock() - t0) / CLOCKS_PER_SEC;
	fprintf(stderr, "ran %llu frames in %.2fs (%.3f ms/frame), room %s, %d instances, sp=%d\n",
		(unsigned long long)vm->frame, secs, frames ? secs * 1000 / frames : 0,
		gd->rooms[vm->room].name, vm->ninstances, vm->sp);
	extern unsigned long long g_colmemo_hits, g_colmemo_misses;
	fprintf(stderr, "collision cache: %llu reused, %llu computed\n", g_colmemo_hits, g_colmemo_misses);
	return 0;
}
