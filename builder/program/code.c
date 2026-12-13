/* Makes pt.code: the game's scripts, translated to C (translate.c), compiled for the Vita by the
 * compiler that comes with the builder (Zig) and put together in the parts layout.txt lists. */
#include "code.h"
#include "plat.h"
#include "translate.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MB (1 << 20)
#define PART_MAX (2 * MB)      /* the Vita loads each part into a block of this size */
#define PACK_MAGIC 0x50434f41u /* "AOCP", as in aot_api.h */
#ifdef __APPLE__
#define COULD_NOT_START "The compiler could not be started. Your Mac may have blocked it: do step 2 in README.txt, then try again."
#else
#define COULD_NOT_START "The compiler could not be started. An antivirus program may have blocked it."
#endif
#define FAST_COST 9            /* how much longer "fast" code takes to compile, per byte of C */

static Blob api_h, gm_h, layout, result;
static char compiler[4300];

typedef struct {
	int part;
	bool fast, table;      /* table: the part's list of functions, no scripts */
	int *code, n;          /* the scripts in it */
	double cost;
	char name[32];
} Piece;
typedef struct { bool fast; int first, n; } Part;   /* its pieces; the table is the last one */

static Piece *pieces;
static int npieces, nparts;
static Part parts[64];
size_t code_win_size;
char code_win_sha[65];

static Blob load_file(const char *dir, const char *name)
{
	char p[4300];
	Blob b;
	snprintf(p, sizeof p, "%s/files/%s", dir, name);
	b.p = plat_read(p, &b.n);
	if (!b.p) {
		printf("The file files/%s is missing. Unpack the whole builder folder, then start it from there.\n", name);
		return b;
	}
	return b;
}

static bool read_layout(void)
{
	int cap = 0;
	for (char *line = layout.p, *next; line && *line; line = next) {
		next = strchr(line, '\n');
		if (next)
			*next++ = 0;
		if (strncmp(line, "data.win ", 9) == 0) {
			if (sscanf(line, "data.win %zu %64s", &code_win_size, code_win_sha) != 2)
				return false;
			continue;
		}
		bool part = strncmp(line, "part ", 5) == 0;
		if (!part && strncmp(line, "piece ", 6) != 0)
			return false;
		if (npieces + 65 > cap)   /* with room for a table per part */
			pieces = realloc(pieces, (size_t)(cap += 128) * sizeof *pieces);
		Piece *c = &pieces[npieces];
		memset(c, 0, sizeof *c);
		if (part) {
			if (nparts == 64)
				return false;
			parts[nparts++] = (Part){ strcmp(line + 5, "fast") == 0, npieces, 0 };
			continue;
		}
		if (!nparts)
			return false;
		int room = 0;
		for (char *s = line + 6; *s;) {
			if (c->n == room)
				c->code = realloc(c->code, (size_t)(room += 256) * sizeof *c->code);
			c->code[c->n++] = (int)strtol(s, &s, 10);
			while (*s == ' ')
				s++;
		}
		c->part = nparts - 1;
		c->fast = parts[nparts - 1].fast;
		parts[nparts - 1].n++;
		npieces++;
	}
	return nparts > 0 && code_win_size > 0;
}

/* --------------------------------------------------------------------------- making pt.code */

static double cost_done, cost_all;   /* these two, stop and the message under plat_lock */
static char trouble[2048];

static Scripts scripts;
static int *order, next_job, njobs;   /* the pieces, dearest first */
static bool stop;
static bool linking;

static void fail(const char *what, const char *log)
{
	plat_lock();
	if (!stop) {
		stop = true;
		int n = snprintf(trouble, sizeof trouble, "%s", what);
		char *p = log ? plat_read(log, NULL) : NULL;
		if (p && *p && n < (int)sizeof trouble)
			snprintf(trouble + n, sizeof trouble - (size_t)n, " The compiler says: %.600s", p);
		free(p);
	}
	plat_unlock();
}

static bool write_file(const char *name, const void *p, size_t n)
{
	FILE *f = fopen(name, "wb");
	bool ok = f && fwrite(p, 1, n, f) == n;
	if (f && fclose(f) != 0)
		ok = false;
	if (!ok)
		fail("A temporary file could not be written. Is the disk full?", NULL);
	return ok;
}

static bool write_piece(Piece *c)
{
	char name[48];
	snprintf(name, sizeof name, "%s.c", c->name);
	FILE *f = fopen(name, "wb");
	if (!f) {
		fail("A temporary file could not be written. Is the disk full?", NULL);
		return false;
	}
	fprintf(f, "#define AOT_GENERATED 1\n#include \"aot_api.h\"\n");
	if (c->table) {
		Part *p = &parts[c->part];
		int total = 0;
		fprintf(f, "#include \"aot_info.h\"\n");
		for (int k = 0; k < 3; k++) {
			fputs(k == 0 ? "" : k == 1 ? "static const int32_t idx[] = { " : "static const AotFn fns[] = { ", f);
			for (int i = p->first; i < p->first + p->n; i++)
				for (int j = 0; j < pieces[i].n; j++, total += k == 0)
					fprintf(f, k == 0 ? "AOT_FN RValue c%d(VM *vm, const AotApi *A);\n" : k == 1 ? "%d, " : "c%d, ",
					        pieces[i].code[j]);
			fputs(k ? "};\n" : "", f);
		}
		fprintf(f, "AOT_EXPORT const AotInfo pt_code_info = { AOT_INFO_HEAD, %d, idx, fns };\n"
		           "AOT_EXPORT const unsigned __stack_chk_guard = 0x5054c0deu;\n", total);
	} else {
		for (int j = 0; j < c->n; j++)
			fwrite(scripts.text[c->code[j]], 1, scripts.len[c->code[j]], f);
	}
	bool bad = ferror(f) != 0;
	if (fclose(f) != 0 || bad) {
		fail("A temporary file could not be written. Is the disk full?", NULL);
		return false;
	}
	return true;
}

#define TARGET "-target", "thumb-linux-musleabihf", "-mcpu=cortex_a9"

static void compile_piece(Piece *c)
{
	char src[48], obj[48], log[48];
	snprintf(src, sizeof src, "%s.c", c->name);
	snprintf(obj, sizeof obj, "%s.o", c->name);
	snprintf(log, sizeof log, "%s.txt", c->name);
	if (!write_piece(c))
		return;
	/* the same options as runtime/build_code.py: 'fast' code for speed, the rest for size */
	const char *a[40] = { compiler, "cc", TARGET, "-mfpu=neon", "-fPIC", "-ffreestanding", "-fvisibility=hidden",
	                      "-fno-stack-protector", "-ffunction-sections", "-fdata-sections", "-fno-unwind-tables",
	                      "-fno-asynchronous-unwind-tables", "-DAOT_VITA=1", "-I.", "-fno-strict-aliasing", "-w" };
	int n = 0;
	while (a[n])
		n++;
	a[n++] = c->fast ? "-O2" : "-Oz";
	if (!c->fast)
		a[n++] = "-DAOT_SMALL=1";
	a[n++] = "-c";
	a[n++] = "-o";
	a[n++] = obj;
	a[n++] = src;
	int r = plat_run((char *const *)a, log);
	if (r != 0)
		fail(r == -1 ? COULD_NOT_START
		             : "The game code could not be compiled.", log);
	remove(src);
}

static uint32_t u32(const char *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint16_t u16(const char *p) { uint16_t v; memcpy(&v, p, 2); return v; }

/* bytes of memory an ELF needs: the end of its highest PT_LOAD */
static size_t image_size(const char *p, size_t n)
{
	if (n < 52 || memcmp(p, "\177ELF", 4) != 0)
		return SIZE_MAX;
	uint32_t at = u32(p + 0x1c), each = u16(p + 0x2a), count = u16(p + 0x2c);
	size_t top = 0;
	for (uint32_t i = 0; i < count; i++, at += each) {
		if (at + 32 > n)
			return SIZE_MAX;
		if (u32(p + at) == 1 && (size_t)u32(p + at + 8) + u32(p + at + 20) > top)
			top = (size_t)u32(p + at + 8) + u32(p + at + 20);
	}
	return top;
}

static void link_part(int k)
{
	char out[32], log[32];
	snprintf(out, sizeof out, "part%d.so", k);
	snprintf(log, sizeof log, "part%d.txt", k);
	Part *p = &parts[k];
	const char **a = calloc((size_t)p->n + 24, sizeof *a);
	char (*names)[40] = calloc((size_t)p->n + 1, sizeof *names);
	const char *head[] = { compiler, "cc", TARGET, "-shared", "-nostdlib", "-Wl,-z,notext", "-Wl,-Bsymbolic",
	                       "-Wl,--gc-sections", "-Wl,--hash-style=sysv", "-s", "-o", out };
	int n = 0;
	for (; n < (int)(sizeof head / sizeof *head); n++)
		a[n] = head[n];
	snprintf(names[0], sizeof names[0], "table%d.o", k);
	a[n++] = names[0];
	for (int i = 0; i < p->n; i++) {
		snprintf(names[i + 1], sizeof names[0], "%s.o", pieces[p->first + i].name);
		a[n++] = names[i + 1];
	}
	int r = plat_run((char *const *)a, log);
	if (r != 0)
		fail("The game code could not be put together.", log);
	free(a);
	free(names);
}

static void worker(void *arg)
{
	(void)arg;
	for (;;) {
		plat_lock();
		int i = stop || next_job == njobs ? -1 : next_job++;
		plat_unlock();
		if (i < 0)
			return;
		double cost = 0;
		if (linking) {
			link_part(i);
			cost = cost_all * 0.02 / nparts;
		} else {
			compile_piece(&pieces[order[i]]);
			cost = pieces[order[i]].cost;
		}
		plat_lock();
		cost_done += cost;
		plat_unlock();
	}
}

static void run_jobs(int n, int threads)
{
	PlatThread *t[64];
	next_job = 0;
	njobs = n;
	for (int i = 0; i < threads; i++)
		t[i] = plat_thread(worker, NULL);
	for (int i = 0; i < threads; i++)
		plat_join(t[i]);
}

static int by_cost(const void *a, const void *b)
{
	double x = pieces[*(const int *)a].cost, y = pieces[*(const int *)b].cost;
	return x < y ? 1 : x > y ? -1 : *(const int *)a - *(const int *)b;
}

static void make_code(void)
{
	if (!translate_scripts(&scripts)) {
		fail("The game's scripts could not be read.", NULL);
		return;
	}
	if (!write_file("aot_api.h", api_h.p, api_h.n) || !write_file("gm.h", gm_h.p, gm_h.n) ||
	    !write_file("aot_info.h", scripts.info, strlen(scripts.info)))
		return;

	double all = 0;
	order = calloc((size_t)(npieces + nparts), sizeof *order);
	for (int i = 0; i < npieces; i++) {
		Piece *c = &pieces[i];
		snprintf(c->name, sizeof c->name, "piece%d", i);
		c->cost = 100000;   /* starting the compiler */
		for (int j = 0; j < c->n; j++) {
			if (c->code[j] < 0 || c->code[j] >= scripts.n || !scripts.text[c->code[j]]) {
				fail("layout.txt does not fit the game.", NULL);
				return;
			}
			c->cost += (double)scripts.len[c->code[j]] * (c->fast ? FAST_COST : 1);
		}
	}
	for (int k = 0; k < nparts; k++) {
		Piece *c = &pieces[npieces + k];
		memset(c, 0, sizeof *c);
		c->part = k;
		c->table = true;
		c->fast = parts[k].fast;
		c->cost = 100000;
		snprintf(c->name, sizeof c->name, "table%d", k);
	}
	for (int i = 0; i < npieces + nparts; i++) {
		order[i] = i;
		all += pieces[i].cost;
	}
	qsort(order, (size_t)(npieces + nparts), sizeof *order, by_cost);
	plat_lock();
	cost_all = all * 1.02;   /* 2% for putting the parts together */
	plat_unlock();

	/* 16 compilers took 6.3 GB in all */
	int threads = plat_cpus(), fit = (int)((plat_ram_gb() - 1) / 0.6);
	threads = threads < fit ? threads : fit;
	threads = threads < 1 ? 1 : threads > 64 ? 64 : threads;
	linking = false;
	run_jobs(npieces + nparts, threads);
	if (stop)
		return;
	linking = true;
	run_jobs(nparts, threads < 4 ? threads : 4);
	if (stop)
		return;

	/* the pack: magic, count, (offset, size) per part, then the parts, 16-byte aligned */
	Blob so[64];
	size_t at = 8 + 8 * (size_t)nparts, total = at;
	for (int k = 0; k < nparts; k++) {
		char name[32];
		snprintf(name, sizeof name, "part%d.so", k);
		so[k].p = plat_read(name, &so[k].n);
		if (!so[k].p || image_size(so[k].p, so[k].n) > PART_MAX) {
			fail("The game code came out wrong.", NULL);
			return;
		}
		total = ((total + 15) & ~(size_t)15) + so[k].n;
	}
	char *out = calloc(total, 1);
	uint32_t head[2] = { PACK_MAGIC, (uint32_t)nparts };
	memcpy(out, head, 8);
	for (int k = 0; k < nparts; k++) {
		at = (at + 15) & ~(size_t)15;
		uint32_t e[2] = { (uint32_t)at, (uint32_t)so[k].n };
		memcpy(out + 8 + 8 * k, e, 8);
		memcpy(out + at, so[k].p, so[k].n);
		at += so[k].n;
		free(so[k].p);
	}
	result = (Blob){ out, total };
}

bool code_setup(const char *files, char *err, size_t errn)
{
	static const struct { const char *name; Blob *to; } need[] = { { "aot_api.h", &api_h }, { "gm.h", &gm_h }, { "layout.txt", &layout } };
	char p[4300];
	for (int i = 0; i < 3; i++) {
		snprintf(p, sizeof p, "%s/%s", files, need[i].name);
		need[i].to->p = plat_read(p, &need[i].to->n);
		if (!need[i].to->p) {
			snprintf(err, errn, "The file files/%s is missing.", need[i].name);
			return false;
		}
	}
#ifdef _WIN32
	snprintf(compiler, sizeof compiler, "%s\\compiler\\zig.exe", files);
#else
	snprintf(compiler, sizeof compiler, "%s/compiler/zig", files);
#endif
	if (!plat_exists(compiler)) {
		snprintf(err, errn, "The compiler in files/compiler is missing.");
		return false;
	}
	if (!read_layout()) {
		snprintf(err, errn, "The file files/layout.txt is damaged.");
		return false;
	}
	return true;
}

bool code_make(Blob *out, char *err, size_t errn)
{
	make_code();
	*out = result;
	snprintf(err, errn, "%s", trouble);
	return result.p != NULL;
}

void code_stop(void)
{
	plat_lock();
	stop = true;
	plat_unlock();
	plat_kill_all();
}

double code_progress(void)
{
	plat_lock();
	double p = cost_all > 0 ? cost_done / cost_all : 0;
	plat_unlock();
	return p;
}
