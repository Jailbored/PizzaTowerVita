/* Render thread: the gfx_* calls of the game thread are recorded into a ring buffer and
 * replayed by a thread of their own through the GL backend (gfx_gl.c, compiled as rgfx_*).
 *
 * On the Vita that takes the GL work (vitaGL's draw calls, the batch flushes, texture
 * uploads, presenting) off the game thread's core: ~2-3 ms of a 16.7 ms frame in a level,
 * and the 3 ms page-upload hitches.
 *
 * - Handles: the GL backend makes textures of its own (palette caches), so the game side
 *   hands out its own texture numbers ("public" ids) and the render thread maps them to the
 *   backend's. A public id can be reused as soon as its free is recorded (the thread
 *   replays in order).
 * - Calls that return something: texture / target creation return a public id at once;
 *   shader creation, uniform lookups (cached after the first), readbacks and the base
 *   sampler wait for the thread to catch up and do them.
 * - Frames: gfx_present records the present and waits until the frame before the last
 *   g_frames_ahead ones has been presented: with 2 (the default) the game can run up to two
 *   frames ahead, so a slow frame can use the time quick frames before it saved, at the cost
 *   of a frame of input delay while the game keeps up.
 * Without gfx_mt_start every call goes straight to the backend.
 */
#include "gfx.h"
#include "gfx_real.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef PT_VITA
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/processmgr.h>
typedef SceUID Sem;
static Sem sem_new(void) { return sceKernelCreateSema("pt_gfx", 0, 0, 0x7fffffff, NULL); }
static void sem_post(Sem s) { sceKernelSignalSema(s, 1); }
static void sem_wait(Sem s) { sceKernelWaitSema(s, 1, NULL); }
static uint64_t now_us(void) { return sceKernelGetProcessTimeWide(); }
#else
#include <SDL.h>
typedef SDL_sem *Sem;
static Sem sem_new(void) { return SDL_CreateSemaphore(0); }
static void sem_post(Sem s) { SDL_SemPost(s); }
static void sem_wait(Sem s) { SDL_SemWait(s); }
static uint64_t now_us(void) { return SDL_GetPerformanceCounter() * 1000000ull / SDL_GetPerformanceFrequency(); }
static SDL_Thread *rt_thread;
#endif

volatile int g_gfx_rt;

#define RING (4u << 20)   /* bytes; a power of two */
#define MAX_PUB 16384

enum {
	OP_WRAP, OP_TEX_CREATE, OP_TEX_CREATE_P8, OP_TEX_ROWS_P8, OP_TEX_FREE, OP_TARGET_CREATE, OP_END_FRAME, OP_SET_TARGET,
	OP_VIEWPORT, OP_PROJECTION, OP_CLEAR, OP_BLEND, OP_FILTER, OP_COLORMASK, OP_ALPHATEST, OP_DRAW, OP_FLUSH,
	OP_SHADER_USE, OP_UNIFORM_F, OP_UNIFORM_FARRAY, OP_UNIFORM_I, OP_SET_SAMPLER, OP_SET_CACHEABLE,
	OP_FRAME_DONE, OP_PRESENT, OP_CALL, OP_QUIT,
};

typedef struct { uint16_t op; uint16_t pad; uint32_t size; } Hdr;   /* size: header included, multiple of 8 */

typedef struct { Hdr h; int pub, w, h2; void *data; int owned; } CTexCreate;
typedef struct { Hdr h; int pub; } CPub;
typedef struct { Hdr h; int a, b, c, d; } CInts;      /* set_target, viewport, colormask, ... */
typedef struct { Hdr h; float f[4]; } CFloats;        /* projection */
typedef struct { Hdr h; uint32_t rgb; float alpha; } CClear;
typedef struct { Hdr h; int en, s, d, sa, da; } CBlend;
typedef struct { Hdr h; int en; float ref; } CAlpha;
typedef struct { Hdr h; int tex, prim, n, pad; } CDraw;   /* followed by n GfxVerts */
typedef struct { Hdr h; int loc, n; } CUniform;          /* followed by n floats / ints */
typedef struct { Hdr h; void (*fn)(void *); void *arg; } CCall;

static uint8_t *ring;
static volatile uint32_t r_head, r_tail;   /* free-running byte counts */
static volatile int c_sleep, p_sleep, f_sleep;
static Sem sem_work, sem_space, sem_sync, sem_frame;
static volatile int active;
static void (*present_fn)(void);
static void (*init_fn)(void);

/* render thread only */
static int pub2real[MAX_PUB];
/* game thread only */
static int free_pub[MAX_PUB], nfree_pub;
static uint32_t frames_queued;
static volatile uint32_t frames_done;
static int cur_sh;
int g_frames_ahead = 2;
static volatile uint64_t st_present_acc, st_idle_acc, st_t0;
static volatile unsigned st_frames;

/* ------------------------------------------------------------ game thread: recording */

static uint32_t ld_acq(volatile uint32_t *p) { return __atomic_load_n(p, __ATOMIC_ACQUIRE); }

static void wake_consumer(void)
{
	if (__atomic_exchange_n(&c_sleep, 0, __ATOMIC_SEQ_CST))
		sem_post(sem_work);
}

/* room for n bytes (a multiple of 8, the header included) in one piece */
static void *rec_begin(uint32_t n, int op)
{
	for (;;) {
		uint32_t head = r_head, pos = head & (RING - 1);
		uint32_t need = n + (pos + n > RING ? RING - pos : 0);
		uint32_t used = head - ld_acq(&r_tail);
		if (RING - used >= need) {
			if (pos + n > RING) {   /* to the start: the rest of the ring is skipped */
				Hdr *w = (Hdr *)(ring + pos);
				w->op = OP_WRAP;
				w->size = RING - pos;
				__atomic_store_n(&r_head, head + (RING - pos), __ATOMIC_SEQ_CST);
				head += RING - pos;
				pos = 0;
			}
			Hdr *hd = (Hdr *)(ring + pos);
			hd->op = (uint16_t)op;
			hd->size = n;
			return hd;
		}
		/* full: wait for the render thread */
		__atomic_store_n(&p_sleep, 1, __ATOMIC_SEQ_CST);
		wake_consumer();
		if (RING - (r_head - __atomic_load_n(&r_tail, __ATOMIC_SEQ_CST)) >= need) {
			if (__atomic_exchange_n(&p_sleep, 0, __ATOMIC_SEQ_CST) == 0)
				sem_wait(sem_space);   /* it posted meanwhile: take that post */
			continue;
		}
		sem_wait(sem_space);
	}
}

static void rec_end(void *cmd)
{
	uint32_t n = ((Hdr *)cmd)->size;
	__atomic_store_n(&r_head, r_head + n, __ATOMIC_SEQ_CST);
	wake_consumer();
}

#define REC(type, op) type *c = rec_begin((uint32_t)((sizeof(type) + 7) & ~7u), op)

static void call_sync(void (*fn)(void *), void *arg)
{
	REC(CCall, OP_CALL);
	c->fn = fn;
	c->arg = arg;
	rec_end(c);
	sem_wait(sem_sync);
}

static int pub_alloc(void)
{
	if (nfree_pub == 0) {
		fprintf(stderr, "[gfx] render thread: out of texture handles\n");
		return 0;
	}
	return free_pub[--nfree_pub];
}

/* ------------------------------------------------------------ render thread: replay */

static int real_of(int pub) { return pub > 0 && pub < MAX_PUB ? pub2real[pub] : 0; }

static void rt_exec(Hdr *h)
{
	switch (h->op) {
	case OP_TEX_CREATE: {
		CTexCreate *c = (CTexCreate *)h;
		pub2real[c->pub] = rgfx_tex_create(c->w, c->h2, c->data);
		if (c->owned)
			free(c->data);
		break;
	}
	case OP_TEX_CREATE_P8: {
		CTexCreate *c = (CTexCreate *)h;
		pub2real[c->pub] = rgfx_tex_create_p8(c->w, c->h2, c->data, (const uint8_t *)c->data + 1024);
		if (c->owned)
			free(c->data);
		break;
	}
	case OP_TEX_ROWS_P8: {
		CTexCreate *c = (CTexCreate *)h;   /* w: the first row */
		rgfx_tex_rows_p8(real_of(c->pub), c->w, c->h2, c->data);
		break;
	}
	case OP_TARGET_CREATE: {
		CTexCreate *c = (CTexCreate *)h;
		pub2real[c->pub] = rgfx_target_create(c->w, c->h2);
		break;
	}
	case OP_TEX_FREE: {
		CPub *c = (CPub *)h;
		rgfx_tex_free(real_of(c->pub));
		pub2real[c->pub] = 0;
		break;
	}
	case OP_END_FRAME: rgfx_end_frame(); break;
	case OP_SET_TARGET: { CInts *c = (CInts *)h; rgfx_set_target(c->a ? real_of(c->a) : 0, c->b, c->c); break; }
	case OP_VIEWPORT: { CInts *c = (CInts *)h; rgfx_set_viewport(c->a, c->b, c->c, c->d); break; }
	case OP_PROJECTION: { CFloats *c = (CFloats *)h; rgfx_set_projection(c->f[0], c->f[1], c->f[2], c->f[3]); break; }
	case OP_CLEAR: { CClear *c = (CClear *)h; rgfx_clear(c->rgb, c->alpha); break; }
	case OP_BLEND: { CBlend *c = (CBlend *)h; rgfx_set_blend(c->en, c->s, c->d, c->sa, c->da); break; }
	case OP_FILTER: { CInts *c = (CInts *)h; rgfx_set_filter(c->a); break; }
	case OP_COLORMASK: { CInts *c = (CInts *)h; rgfx_set_colormask(c->a, c->b, c->c, c->d); break; }
	case OP_ALPHATEST: { CAlpha *c = (CAlpha *)h; rgfx_set_alphatest(c->en, c->ref); break; }
	case OP_DRAW: {
		CDraw *c = (CDraw *)h;
		rgfx_draw(c->tex ? real_of(c->tex) : 0, c->prim, (const GfxVert *)(c + 1), c->n);
		break;
	}
	case OP_FLUSH: rgfx_flush(); break;
	case OP_SHADER_USE: { CInts *c = (CInts *)h; rgfx_shader_use(c->a); break; }
	case OP_UNIFORM_F: { CUniform *c = (CUniform *)h; rgfx_uniform_f(c->loc, c->n, (const float *)(c + 1)); break; }
	case OP_UNIFORM_FARRAY: { CUniform *c = (CUniform *)h; rgfx_uniform_farray(c->loc, c->n, (const float *)(c + 1)); break; }
	case OP_UNIFORM_I: { CUniform *c = (CUniform *)h; rgfx_uniform_i(c->loc, c->n, (const int *)(c + 1)); break; }
	case OP_SET_SAMPLER: { CInts *c = (CInts *)h; rgfx_set_sampler(c->a, c->b ? real_of(c->b) : 0); break; }
	case OP_SET_CACHEABLE: { CInts *c = (CInts *)h; rgfx_shader_set_cacheable(c->a); break; }
	case OP_FRAME_DONE: rgfx_frame_done(); break;
	case OP_PRESENT: {
		uint64_t t0 = now_us();
		if (present_fn)
			present_fn();
		rgfx_end_frame();
		st_present_acc += now_us() - t0;
		st_frames++;
		__atomic_store_n(&frames_done, frames_done + 1, __ATOMIC_SEQ_CST);
		if (__atomic_exchange_n(&f_sleep, 0, __ATOMIC_SEQ_CST))
			sem_post(sem_frame);
		break;
	}
	case OP_CALL: {
		CCall *c = (CCall *)h;
		c->fn(c->arg);
		sem_post(sem_sync);
		break;
	}
	}
}

#ifdef PT_VITA
static int rt_main(SceSize args, void *argp)
{
	(void)args; (void)argp;
#else
static int rt_main(void *unused)
{
	(void)unused;
#endif
	if (init_fn)
		init_fn();
	g_gfx_rt = 1;
	for (;;) {
		uint32_t tail = r_tail;
		if (tail == ld_acq(&r_head)) {
			__atomic_store_n(&c_sleep, 1, __ATOMIC_SEQ_CST);
			if (tail == __atomic_load_n(&r_head, __ATOMIC_SEQ_CST)) {
				uint64_t t0 = now_us();
				sem_wait(sem_work);
				st_idle_acc += now_us() - t0;
			} else if (__atomic_exchange_n(&c_sleep, 0, __ATOMIC_SEQ_CST) == 0) {
				sem_wait(sem_work);   /* the producer posted meanwhile: take that post */
			}
			continue;
		}
		Hdr *h = (Hdr *)(ring + (tail & (RING - 1)));
		uint32_t n = h->size;
		if (h->op == OP_QUIT) {
			__atomic_store_n(&r_tail, tail + n, __ATOMIC_SEQ_CST);
			break;
		}
		if (h->op != OP_WRAP)
			rt_exec(h);
		__atomic_store_n(&r_tail, tail + n, __ATOMIC_SEQ_CST);
		if (__atomic_exchange_n(&p_sleep, 0, __ATOMIC_SEQ_CST))
			sem_post(sem_space);
	}
	g_gfx_rt = 0;
	return 0;
}

bool gfx_mt_start(void (*thread_init)(void), void (*present)(void))
{
	if (active)
		return true;
	ring = malloc(RING);
	if (!ring)
		return false;
	present_fn = present;
	init_fn = thread_init;
	sem_work = sem_new();
	sem_space = sem_new();
	sem_sync = sem_new();
	sem_frame = sem_new();
	nfree_pub = 0;
	for (int i = MAX_PUB - 1; i >= 1; i--)
		free_pub[nfree_pub++] = i;
	st_t0 = now_us();
#ifdef PT_VITA
	/* core 1 (the game is on core 0, the sound mixer on core 2); above the page loader */
	SceUID th = sceKernelCreateThread("pt_render", rt_main, 100, 0x100000, 0, SCE_KERNEL_CPU_MASK_USER_1, NULL);
	if (th < 0 || sceKernelStartThread(th, 0, NULL) < 0) {
		fprintf(stderr, "[gfx] render thread could not start (0x%08x)\n", (unsigned)th);
		return false;
	}
#else
	rt_thread = SDL_CreateThread(rt_main, "pt_render", NULL);
	if (!rt_thread)
		return false;
#endif
	active = 1;
	fprintf(stderr, "[gfx] render thread on\n");
	return true;
}

void gfx_mt_set_present(void (*present)(void)) { present_fn = present; }
bool gfx_mt_active(void) { return active; }

static void nop(void *a) { (void)a; }
void gfx_mt_sync(void)
{
	if (active)
		call_sync(nop, NULL);
}

void gfx_mt_stop(void)
{
	if (!active)
		return;
	REC(Hdr, OP_QUIT);
	rec_end(c);
#ifndef PT_VITA
	SDL_WaitThread(rt_thread, NULL);
#else
	while (r_tail != r_head)
		sceKernelDelayThread(1000);
#endif
	active = 0;
}

void gfx_mt_stats(double *busy_ms, double *present_ms, double *idle_ms, unsigned *frames)
{
	uint64_t now = now_us();
	uint64_t all = now - st_t0, pr = st_present_acc, id = st_idle_acc;
	unsigned f = st_frames;
	st_present_acc = st_idle_acc = 0;
	st_frames = 0;
	st_t0 = now;
	*present_ms = pr / 1000.0;
	*idle_ms = id / 1000.0;
	*busy_ms = all > pr + id ? (all - pr - id) / 1000.0 : 0;
	*frames = f;
}

/* ------------------------------------------------------------ the gfx_* API */

bool gfx_init(void) { return rgfx_init(); }
void gfx_shutdown(void) { if (!active) rgfx_shutdown(); }

static int tex_create(int op, int w, int h, void *data, int owned)
{
	if (!active) {
		int t = op == OP_TEX_CREATE ? rgfx_tex_create(w, h, data)
		                            : rgfx_tex_create_p8(w, h, data, (const uint8_t *)data + 1024);
		if (owned)
			free(data);
		return t;
	}
	int pub = pub_alloc();
	if (!pub) {
		if (owned)
			free(data);
		return 0;
	}
	REC(CTexCreate, op);
	c->pub = pub;
	c->w = w;
	c->h2 = h;
	c->data = data;
	c->owned = owned;
	rec_end(c);
	return pub;
}

int gfx_tex_create(int w, int h, const void *rgba)
{
	if (!active)
		return rgfx_tex_create(w, h, rgba);
	void *copy = NULL;
	if (rgba) {
		copy = malloc((size_t)w * h * 4);
		if (!copy)
			return 0;
		memcpy(copy, rgba, (size_t)w * h * 4);
	}
	return tex_create(OP_TEX_CREATE, w, h, copy, 1);
}

int gfx_tex_create_p8(int w, int h, const void *palette, const uint8_t *indices)
{
	if (!active)
		return rgfx_tex_create_p8(w, h, palette, indices);
	uint8_t *buf = malloc(1024 + (size_t)w * h);
	if (!buf)
		return 0;
	memcpy(buf, palette, 1024);
	memcpy(buf + 1024, indices, (size_t)w * h);
	return tex_create(OP_TEX_CREATE_P8, w, h, buf, 1);
}

int gfx_tex_create_owned(int w, int h, void *rgba) { return tex_create(OP_TEX_CREATE, w, h, rgba, 1); }
int gfx_tex_create_p8_owned(int w, int h, void *buf) { return tex_create(OP_TEX_CREATE_P8, w, h, buf, 1); }

void gfx_tex_rows_p8(int tex, int y, int h, uint8_t *rows)
{
	if (!active) {
		rgfx_tex_rows_p8(tex, y, h, rows);
		return;
	}
	if (tex <= 0 || tex >= MAX_PUB) {
		free(rows);
		return;
	}
	REC(CTexCreate, OP_TEX_ROWS_P8);
	c->pub = tex;
	c->w = y;
	c->h2 = h;
	c->data = rows;
	c->owned = 1;
	rec_end(c);
}

int gfx_target_create(int w, int h)
{
	if (!active)
		return rgfx_target_create(w, h);
	int pub = pub_alloc();
	if (!pub)
		return 0;
	REC(CTexCreate, OP_TARGET_CREATE);
	c->pub = pub;
	c->w = w;
	c->h2 = h;
	c->data = NULL;
	c->owned = 0;
	rec_end(c);
	return pub;
}

void gfx_tex_free(int tex)
{
	if (!active) {
		rgfx_tex_free(tex);
		return;
	}
	if (tex <= 0 || tex >= MAX_PUB)
		return;
	REC(CPub, OP_TEX_FREE);
	c->pub = tex;
	rec_end(c);
	free_pub[nfree_pub++] = tex;   /* reusable now: the thread frees it before any later create */
}

void gfx_end_frame(void)
{
	if (!active) {
		rgfx_end_frame();
		return;
	}
	REC(Hdr, OP_END_FRAME);
	rec_end(c);
}

typedef struct { int tex, x, y, w, h; void *rgba; } ReadArgs;
static void do_tex_read(void *p) { ReadArgs *a = p; rgfx_tex_read(real_of(a->tex), a->x, a->y, a->w, a->h, a->rgba); }
static void do_read_screen(void *p) { ReadArgs *a = p; rgfx_read_screen(a->w, a->h, a->rgba); }

void gfx_tex_read(int tex, int x, int y, int w, int h, void *rgba)
{
	if (!active) {
		rgfx_tex_read(tex, x, y, w, h, rgba);
		return;
	}
	ReadArgs a = { tex, x, y, w, h, rgba };
	call_sync(do_tex_read, &a);
}

void gfx_read_screen(int w, int h, void *rgba)
{
	if (!active) {
		rgfx_read_screen(w, h, rgba);
		return;
	}
	ReadArgs a = { 0, 0, 0, w, h, rgba };
	call_sync(do_read_screen, &a);
}

#define REC_INTS(OP, A, B, C, D) do { REC(CInts, OP); c->a = (A); c->b = (B); c->c = (C); c->d = (D); rec_end(c); } while (0)

void gfx_set_target(int tex, int w, int h)
{
	if (!active) { rgfx_set_target(tex, w, h); return; }
	REC_INTS(OP_SET_TARGET, tex, w, h, 0);
}

void gfx_set_viewport(int x, int y, int w, int h)
{
	if (!active) { rgfx_set_viewport(x, y, w, h); return; }
	REC_INTS(OP_VIEWPORT, x, y, w, h);
}

void gfx_set_projection(float l, float t, float r, float b)
{
	if (!active) { rgfx_set_projection(l, t, r, b); return; }
	REC(CFloats, OP_PROJECTION);
	c->f[0] = l, c->f[1] = t, c->f[2] = r, c->f[3] = b;
	rec_end(c);
}

void gfx_clear(uint32_t rgb, float alpha)
{
	if (!active) { rgfx_clear(rgb, alpha); return; }
	REC(CClear, OP_CLEAR);
	c->rgb = rgb;
	c->alpha = alpha;
	rec_end(c);
}

/* the last state recorded, to skip repeats (the backend skips them too, but each one
 * recorded is ring traffic and a replay) */
static int last_blend[5] = { -1, -1, -1, -1, -1 };

void gfx_set_blend(bool enable, int src, int dst, int src_a, int dst_a)
{
	if (!active) { rgfx_set_blend(enable, src, dst, src_a, dst_a); return; }
	int s[5] = { enable, src, dst, src_a, dst_a };
	if (memcmp(s, last_blend, sizeof s) == 0)
		return;
	memcpy(last_blend, s, sizeof s);
	REC(CBlend, OP_BLEND);
	c->en = enable, c->s = src, c->d = dst, c->sa = src_a, c->da = dst_a;
	rec_end(c);
}

void gfx_set_filter(bool linear)
{
	if (!active) { rgfx_set_filter(linear); return; }
	REC_INTS(OP_FILTER, linear, 0, 0, 0);
}

void gfx_set_colormask(bool r, bool g, bool b, bool a)
{
	if (!active) { rgfx_set_colormask(r, g, b, a); return; }
	REC_INTS(OP_COLORMASK, r, g, b, a);
}

void gfx_set_alphatest(bool enable, float ref)
{
	if (!active) { rgfx_set_alphatest(enable, ref); return; }
	REC(CAlpha, OP_ALPHATEST);
	c->en = enable;
	c->ref = ref;
	rec_end(c);
}

void gfx_draw(int tex, int prim, const GfxVert *v, int n)
{
	if (!active) { rgfx_draw(tex, prim, v, n); return; }
	/* very long vertex lists go in pieces (whole triangles / lines) */
	const int maxn = 6 * 4096;
	while (n > 0) {
		int k = n > maxn ? maxn : n;
		uint32_t bytes = (uint32_t)(((sizeof(CDraw) + (size_t)k * sizeof(GfxVert)) + 7) & ~(size_t)7);
		CDraw *c = rec_begin(bytes, OP_DRAW);
		c->tex = tex;
		c->prim = prim;
		c->n = k;
		memcpy(c + 1, v, (size_t)k * sizeof(GfxVert));
		rec_end(c);
		v += k;
		n -= k;
	}
}

void gfx_flush(void)
{
	if (!active) { rgfx_flush(); return; }
	REC(Hdr, OP_FLUSH);
	rec_end(c);
}

/* shaders: creation waits for the thread (compiling is slow anyway); validity, uniform
 * locations and the base sampler are remembered here */
#define MAX_SH 64
static bool sh_valid[MAX_SH];
static int sh_base[MAX_SH];
static bool sh_base_known[MAX_SH];

typedef struct { const char *vs, *fs; char *log; int logsize; int ret; } ShArgs;
static void do_shader_create(void *p) { ShArgs *a = p; a->ret = rgfx_shader_create(a->vs, a->fs, a->log, a->logsize); }

int gfx_shader_create(const char *vs, const char *fs, char *log, int logsize)
{
	int r;
	if (!active) {
		r = rgfx_shader_create(vs, fs, log, logsize);
	} else {
		ShArgs a = { vs, fs, log, logsize, 0 };
		call_sync(do_shader_create, &a);
		r = a.ret;
	}
	if (r > 0 && r < MAX_SH)
		sh_valid[r] = true;
	return r;
}

void gfx_shader_use(int sh)
{
	if (!active) { rgfx_shader_use(sh); return; }
	if (sh < 0 || sh >= MAX_SH || !sh_valid[sh])
		sh = 0;
	if (sh == cur_sh)
		return;
	cur_sh = sh;
	REC_INTS(OP_SHADER_USE, sh, 0, 0, 0);
}

typedef struct { int sh; const char *name; int ret; } UArgs;
static void do_uniform(void *p) { UArgs *a = p; a->ret = rgfx_shader_uniform(a->sh, a->name); }
static void do_base(void *p) { UArgs *a = p; a->ret = gfx_gl_base_sampler_of(a->sh); }

#define UC_SIZE 512
static struct { int sh; char *name; int loc; } ucache[UC_SIZE];

static uint32_t name_hash(int sh, const char *s)
{
	uint32_t h = 2166136261u ^ (uint32_t)sh;
	while (*s)
		h = (h ^ (uint8_t)*s++) * 16777619u;
	return h;
}

int gfx_shader_uniform(int sh, const char *name)
{
	if (!active)
		return rgfx_shader_uniform(sh, name);
	uint32_t i = name_hash(sh, name) & (UC_SIZE - 1);
	for (int k = 0; k < UC_SIZE; k++, i = (i + 1) & (UC_SIZE - 1)) {
		if (!ucache[i].name)
			break;
		if (ucache[i].sh == sh && strcmp(ucache[i].name, name) == 0)
			return ucache[i].loc;
	}
	UArgs a = { sh, name, -1 };
	call_sync(do_uniform, &a);
	if (!ucache[i].name) {
		ucache[i].sh = sh;
		ucache[i].name = strdup(name);
		ucache[i].loc = a.ret;
	}
	return a.ret;
}

int gfx_base_sampler(void)
{
	if (!active)
		return rgfx_base_sampler();
	int sh = cur_sh;
	if (!sh_base_known[sh]) {
		UArgs a = { sh, NULL, -1 };
		call_sync(do_base, &a);
		sh_base[sh] = a.ret;
		sh_base_known[sh] = true;
	}
	return sh_base[sh];
}

static void rec_uniform(int op, int loc, int n, const void *v)
{
	uint32_t bytes = (uint32_t)((sizeof(CUniform) + (size_t)n * 4 + 7) & ~(size_t)7);
	CUniform *c = rec_begin(bytes, op);
	c->loc = loc;
	c->n = n;
	memcpy(c + 1, v, (size_t)n * 4);
	rec_end(c);
}

void gfx_uniform_f(int loc, int n, const float *v)
{
	if (!active) { rgfx_uniform_f(loc, n, v); return; }
	if (loc < 0)
		return;
	rec_uniform(OP_UNIFORM_F, loc, n < 1 ? 1 : n > 4 ? 4 : n, v);
}

void gfx_uniform_farray(int loc, int count, const float *v)
{
	if (!active) { rgfx_uniform_farray(loc, count, v); return; }
	if (loc < 0 || count <= 0)
		return;
	rec_uniform(OP_UNIFORM_FARRAY, loc, count, v);
}

void gfx_uniform_i(int loc, int n, const int *v)
{
	if (!active) { rgfx_uniform_i(loc, n, v); return; }
	if (loc < 0)
		return;
	rec_uniform(OP_UNIFORM_I, loc, n < 1 ? 1 : n > 4 ? 4 : n, v);
}

void gfx_set_sampler(int loc, int tex)
{
	if (!active) { rgfx_set_sampler(loc, tex); return; }
	if (loc < 0)
		return;
	REC_INTS(OP_SET_SAMPLER, loc, tex, 0, 0);
}

void gfx_shader_set_cacheable(int sh)
{
	if (!active) { rgfx_shader_set_cacheable(sh); return; }
	REC_INTS(OP_SET_CACHEABLE, sh, 0, 0, 0);
}

void gfx_frame_done(void)
{
	if (!active) { rgfx_frame_done(); return; }
	REC(Hdr, OP_FRAME_DONE);
	rec_end(c);
}

void gfx_present(void)
{
	if (!active) {
		if (present_fn)
			present_fn();
		rgfx_end_frame();
		return;
	}
	REC(Hdr, OP_PRESENT);
	rec_end(c);
	frames_queued++;
	/* g_frames_ahead frames in flight: wait until the one before them has been presented */
	int ahead = g_frames_ahead < 1 ? 1 : g_frames_ahead > 3 ? 3 : g_frames_ahead;
	uint32_t want = frames_queued - (uint32_t)ahead;
	while ((int32_t)(__atomic_load_n(&frames_done, __ATOMIC_SEQ_CST) - want) < 0) {
		__atomic_store_n(&f_sleep, 1, __ATOMIC_SEQ_CST);
		if ((int32_t)(__atomic_load_n(&frames_done, __ATOMIC_SEQ_CST) - want) >= 0) {
			if (__atomic_exchange_n(&f_sleep, 0, __ATOMIC_SEQ_CST) == 0)
				sem_wait(sem_frame);
			break;
		}
		sem_wait(sem_frame);
	}
}
