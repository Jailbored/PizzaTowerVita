/* Drawing: textures, sprites, text, shapes, surfaces, shaders, layers,
 * cameras and the per-frame draw order. All GPU work goes through gfx.h.
 *
 * Frame order (as the game expects it):
 *   Pre Draw (window) -> per view: Draw Begin / Draw (+ layers) / Draw End
 *   into the application surface -> app surface to window (if enabled) ->
 *   Post Draw (window) -> Draw GUI Begin / Draw GUI / Draw GUI End (window).
 */
#include "builtins.h"
#include "gfx.h"
#include "prof.h"
#include "png.h"
#include "ttf.h"


/* window state, kept current by the frontend */
int g_win_w = 960, g_win_h = 540;
bool g_fullscreen;
void (*g_plat_window_size)(int w, int h);
void (*g_plat_fullscreen)(bool on);
bool g_render_enabled = true;

static VM *gvm;
static GameData *gd;

/* ============================================================ textures */

/* GameMaker texture ids: 0..npages-1 are the data.win pages, later ids are
 * runtime textures (surfaces, sprites made from surfaces). */
typedef struct {
	int gfx;            /* backend handle, 0 = not loaded */
	int w, h;
	bool page;
	bool failed;
	uint32_t last_use;  /* frame of the last use (pages and pack atlases) */
	uint32_t bytes;     /* memory the loaded page takes */
	struct BigPic *big; /* a picture from a file, kept as tiles (sprite_add) */
} GTex;

static GTex *gtex;
static int ngtex, cap_gtex;
static int pages_loaded;
static size_t page_bytes;          /* memory of the loaded pages / atlases */
static uint32_t tex_frame = 1;     /* counts drawn frames, for eviction */
size_t g_tex_budget;               /* 0 = no limit; pages beyond it are evicted */
/* Soft limit (0 = none), sized to fit video memory on the Vita: beyond it, pages that
 * have not been drawn for g_tex_idle_frames (left behind in earlier rooms) are dropped
 * first, so the current room's pages can stay in VRAM. Pages still in use are never
 * dropped for it; past it they simply spill into slower memory. */
size_t g_tex_soft_budget;
uint32_t g_tex_idle_frames = 300;
unsigned g_tex_evictions;          /* pages dropped so far (diagnostics) */
uint64_t g_page_load_us, g_page_load_n, g_page_load_px;   /* texture page loads so far */
uint64_t g_page_read_us;   /* of g_page_load_us: reading (and decompressing) from the pack */
static uint64_t pl_read_us, pl_evict_us, pl_up_us;   /* the last load, for the slow-load line */
static int pl_evicted;
static bool pl_prefetched;   /* the last load came from the background loader */

static int gtex_new(int w, int h, int gfx)
{
	if (ngtex == cap_gtex) {
		cap_gtex = cap_gtex ? cap_gtex * 2 : 1024;
		gtex = realloc(gtex, cap_gtex * sizeof(GTex));
	}
	GTex *t = &gtex[ngtex];
	memset(t, 0, sizeof(*t));
	t->w = w;
	t->h = h;
	t->gfx = gfx;
	return ngtex++;
}

/* drops the least recently used pages (not used this frame) until the new
 * page of `need` bytes fits the budget */
static int lru_page(uint32_t used_before)
{
	int victim = -1;
	for (int i = 0; i < gd->npages; i++)
		if (gtex[i].gfx && gtex[i].last_use < used_before &&
		    (victim < 0 || gtex[i].last_use < gtex[victim].last_use))
			victim = i;
	return victim;
}

static void drop_page(int i)
{
	gfx_flush();
	gfx_tex_free(gtex[i].gfx);
	gtex[i].gfx = 0;
	page_bytes -= gtex[i].bytes;
	pages_loaded--;
	g_tex_evictions++;
}

static void evict_pages(size_t need)
{
	/* soft limit: only pages idle for a while */
	if (g_tex_soft_budget && tex_frame > g_tex_idle_frames) {
		while (page_bytes + need > g_tex_soft_budget) {
			int victim = lru_page(tex_frame - g_tex_idle_frames);
			if (victim < 0)
				break;
			drop_page(victim);
		}
	}
	/* hard limit: anything not used this frame */
	while (g_tex_budget && page_bytes + need > g_tex_budget) {
		int victim = lru_page(tex_frame);
		if (victim < 0)
			return;     /* everything loaded is in use this frame */
		drop_page(victim);
	}
}

/* ---------------------------------------------------- background page loading
 * Room entries stalled on page loads (60-250 ms on the console): reading an atlas from the
 * card and decompressing it is about three quarters of a load, uploading it the rest. When a
 * room starts, the pages its layers and instances use are queued, then those of the rooms its
 * doors lead to (instances with a targetRoom); a thread on the second core (Vita) reads and
 * decompresses them into memory, so on first use only the upload is left. On the PC the same
 * queue is worked one page a frame at the end of the frame, which keeps it testable without
 * threads. Pages that are textures already are not queued; at most PF_CAP bytes are held. */
#define PF_CAP ((size_t)24 << 20)
#define PF_QMAX 4096
enum { PF_NONE, PF_QUEUED, PF_LOADING, PF_READY };
typedef struct {
	volatile uint8_t state;
	uint8_t want;
	uint8_t *px;
	uint32_t bytes;
} PfSlot;
static PfSlot *pf;
static int pf_q[PF_QMAX], pf_qhead, pf_qtail;
static size_t pf_held;   /* bytes in READY and LOADING pages */
unsigned g_pf_hits, g_pf_waits, g_pf_dropped, g_pf_queued;
uint64_t g_pf_wait_us;
#ifdef PT_VITA
#include <psp2/kernel/threadmgr.h>
static SceKernelLwMutexWork pf_mtx;
#define PF_LOCK() sceKernelLockLwMutex(&pf_mtx, 1, NULL)
#define PF_UNLOCK() sceKernelUnlockLwMutex(&pf_mtx, 1)
#else
#define PF_LOCK() ((void)0)
#define PF_UNLOCK() ((void)0)
#endif

static size_t pf_est(int i)
{
	TexPage *pg = &gd->pages[i];
	return pg->format == 1 ? (size_t)pg->w * pg->h + 1024 : (size_t)pg->w * pg->h * 4;
}

/* reads the next queued page; false when the queue is empty. The worker's side: it touches
 * only pf, the queue and the pack reader (sceIoPread, safe beside the main thread's reads). */
static bool pf_step(void)
{
	PF_LOCK();
	int i = -1;
	while (pf_qhead != pf_qtail) {
		int c = pf_q[pf_qhead];
		pf_qhead = (pf_qhead + 1) % PF_QMAX;
		if (pf[c].state == PF_QUEUED) {
			i = c;
			break;
		}
	}
	if (i < 0) {
		PF_UNLOCK();
		return false;
	}
	size_t est = pf_est(i);
	if (pf_held + est > PF_CAP) {
		pf[i].state = PF_NONE;
		g_pf_dropped++;
		PF_UNLOCK();
		return true;
	}
	pf[i].state = PF_LOADING;
	pf_held += est;
	PF_UNLOCK();
	uint8_t *px = pack_read(gd, i);
	PF_LOCK();
	if (px) {
		pf[i].px = px;
		pf[i].bytes = (uint32_t)est;
		pf[i].state = PF_READY;
	} else {
		pf_held -= est;
		pf[i].state = PF_NONE;
	}
	PF_UNLOCK();
	return true;
}

#ifdef PT_VITA
static void pl_write_pending(void);

static int pf_thread(SceSize args, void *argp)
{
	(void)args;
	(void)argp;
	for (;;)
		if (!pf_step()) {
			pl_write_pending();
			sceKernelDelayThread(1000);
		}
	return 0;
}
#endif

/* Pages a room loaded that its layers and instances do not name (backgrounds the game's code
 * picks, effects, HUD pieces) are remembered per room and kept on the card, so the next visit
 * reads them ahead too, whichever way it is entered. The file is tied to the texture pack by a
 * hash of its page table; one from another pack is ignored. Written by the loader thread. */
#define PL_MAX 160          /* pages remembered per room */
#define PL_MAGIC 0x4c465450u  /* "PTFL" */
static uint16_t **pl_pages;
static uint16_t *pl_n;
static uint32_t pl_hash;
static bool pl_dirty;
#ifdef PT_VITA
static uint8_t *pl_out;      /* a file image waiting for the loader thread to write it */
static size_t pl_out_len;
#define PL_PATH "ux0:data/PizzaTower/prefetch.dat"
#else
#define PL_PATH getenv("PT_PREFETCH_FILE")
#endif

static void pl_learn(int room, int page)
{
	if (!pl_pages || room < 0 || room >= gd->nrooms || pl_n[room] >= PL_MAX)
		return;
	for (int k = 0; k < pl_n[room]; k++)
		if (pl_pages[room][k] == page)
			return;
	if (!pl_pages[room])
		pl_pages[room] = malloc(PL_MAX * sizeof(uint16_t));
	pl_pages[room][pl_n[room]++] = (uint16_t)page;
	pl_dirty = true;
}

static void pl_load(void)
{
	uint32_t h = 2166136261u;
	for (int i = 0; i < gd->npages; i++) {
		uint32_t v[4] = { (uint32_t)gd->pages[i].w, (uint32_t)gd->pages[i].h, gd->pages[i].blob, gd->pages[i].len };
		for (int k = 0; k < 16; k++)
			h = (h ^ ((uint8_t *)v)[k]) * 16777619u;
	}
	pl_hash = h;
	if (gd->npages > 65535)
		return;
	pl_pages = calloc(gd->nrooms, sizeof(uint16_t *));
	pl_n = calloc(gd->nrooms, sizeof(uint16_t));
	const char *path = PL_PATH;
	FILE *f = path ? fopen(path, "rb") : NULL;
	if (!f)
		return;
	uint32_t hdr[3];
	int rooms = 0, pages = 0;
	if (fread(hdr, 4, 3, f) == 3 && hdr[0] == PL_MAGIC && hdr[1] == pl_hash) {
		for (uint32_t r = 0; r < hdr[2]; r++) {
			uint16_t rn[2];
			if (fread(rn, 2, 2, f) != 2)
				break;
			for (int k = 0; k < rn[1]; k++) {
				uint16_t p;
				if (fread(&p, 2, 1, f) != 1)
					break;
				if (rn[0] < gd->nrooms && p < gd->npages)
					pl_learn(rn[0], p);
			}
			rooms++;
			pages += rn[1];
		}
	}
	fclose(f);
	pl_dirty = false;
	fprintf(stderr, "[prefetch] %s: %d pages remembered for %d rooms\n", path, pages, rooms);
}

/* a file image of what is remembered, for the loader thread (the PC writes it at once) */
static void pl_save(void)
{
	const char *path = PL_PATH;
	if (!pl_pages || !pl_dirty || !path)
		return;
	pl_dirty = false;
	uint32_t nr = 0;
	size_t len = 12;
	for (int r = 0; r < gd->nrooms; r++)
		if (pl_n[r]) {
			nr++;
			len += 4 + 2 * (size_t)pl_n[r];
		}
	uint8_t *b = malloc(len), *o = b + 12;
	uint32_t hdr[3] = { PL_MAGIC, pl_hash, nr };
	memcpy(b, hdr, 12);
	for (int r = 0; r < gd->nrooms; r++)
		if (pl_n[r]) {
			uint16_t rn[2] = { (uint16_t)r, pl_n[r] };
			memcpy(o, rn, 4);
			memcpy(o + 4, pl_pages[r], 2 * (size_t)pl_n[r]);
			o += 4 + 2 * (size_t)pl_n[r];
		}
#ifdef PT_VITA
	PF_LOCK();
	free(pl_out);
	pl_out = b;
	pl_out_len = len;
	PF_UNLOCK();
#else
	FILE *f = fopen(path, "wb");
	if (f) {
		fwrite(b, 1, len, f);
		fclose(f);
	}
	free(b);
#endif
}

#ifdef PT_VITA
/* the loader thread's side: write a waiting file image */
static void pl_write_pending(void)
{
	PF_LOCK();
	uint8_t *b = pl_out;
	size_t len = pl_out_len;
	pl_out = NULL;
	PF_UNLOCK();
	if (!b)
		return;
	FILE *f = fopen(PL_PATH ".tmp", "wb");
	bool ok = f && fwrite(b, 1, len, f) == len;
	if (f && fclose(f) != 0)
		ok = false;
	if (ok) {
		remove(PL_PATH);
		rename(PL_PATH ".tmp", PL_PATH);
	}
	free(b);
}
#endif

static void pf_init(void)
{
	if (!gd->packed || !gd->npages)
		return;
	pf = calloc(gd->npages, sizeof(PfSlot));
	pl_load();
#ifdef PT_VITA
	sceKernelCreateLwMutex(&pf_mtx, "pt_pageload", 0, 0, NULL);
	SceUID th = sceKernelCreateThread("pt_pageload", pf_thread, 0x10000100, 0x10000, 0, SCE_KERNEL_CPU_MASK_USER_1,
	                                  NULL);
	if (th < 0 || sceKernelStartThread(th, 0, NULL) < 0) {
		fprintf(stderr, "[prefetch] no loader thread (0x%08x); pages load when drawn\n", (unsigned)th);
		free(pf);
		pf = NULL;
	}
#endif
}

/* the main thread's side: the page's pixels if the loader has them (waiting if it is
 * reading that page right now); a queued page is taken off the queue */
static uint8_t *pf_take(int i)
{
	if (!pf)
		return NULL;
	PF_LOCK();
	if (pf[i].state == PF_QUEUED)
		pf[i].state = PF_NONE;
	uint64_t w0 = 0;
	while (pf[i].state == PF_LOADING) {
		PF_UNLOCK();
		if (!w0)
			w0 = plat_time_us();
#ifdef PT_VITA
		sceKernelDelayThread(200);
#endif
		PF_LOCK();
	}
	uint8_t *px = NULL;
	if (pf[i].state == PF_READY) {
		px = pf[i].px;
		pf[i].px = NULL;
		pf_held -= pf[i].bytes;
		pf[i].state = PF_NONE;
	}
	PF_UNLOCK();
	if (w0) {
		g_pf_waits++;
		g_pf_wait_us += plat_time_us() - w0;
	}
	if (px)
		g_pf_hits++;
	return px;
}

static int *pf_list, pf_n, pf_cap;

static void pf_add_page(int p)
{
	if (p < 0 || p >= gd->npages || pf[p].want)
		return;
	pf[p].want = 1;
	if (pf_n == pf_cap) {
		pf_cap = pf_cap ? pf_cap * 2 : 256;
		pf_list = realloc(pf_list, pf_cap * sizeof(int));
	}
	pf_list[pf_n++] = p;
}

static void pf_add_item(int item)
{
	if (item >= 0 && item < gd->nitems)
		pf_add_page(gd->items[item].tex);
}

static void pf_add_sprite(int s)
{
	if (s < 0 || s >= gd->nsprites)
		return;
	for (int f = 0; f < gd->sprites[s].nframes; f++)
		pf_add_item(gd->sprites[s].frames[f]);
}

static uint32_t pf_u32(uint32_t o)
{
	uint32_t v;
	memcpy(&v, gd->file + o, 4);
	return v;
}

/* the pages a room's layers (as instance.c layers_load reads them) and instances use */
static void pf_add_room(int room)
{
	Room *r = &gd->rooms[room];
	for (int i = 0; i < r->nlayers; i++) {
		RoomLayer *RL = &r->layers[i];
		uint32_t d = RL->data;
		if (RL->type == 1) {
			if (pf_u32(d))
				pf_add_sprite((int32_t)pf_u32(d + 8));
		} else if (RL->type == 3) {
			uint32_t tl = pf_u32(d), sl = pf_u32(d + 4);
			int nt = tl ? (int)pf_u32(tl) : 0, ns = sl ? (int)pf_u32(sl) : 0;
			for (int k = 0; k < nt; k++)
				pf_add_sprite((int32_t)pf_u32(pf_u32(tl + 4 + k * 4) + 8));
			for (int k = 0; k < ns; k++)
				pf_add_sprite((int32_t)pf_u32(pf_u32(sl + 4 + k * 4) + 4));
		} else if (RL->type == 4) {
			int ts = (int32_t)pf_u32(d);
			if (ts >= 0 && ts < gd->ntilesets)
				pf_add_item(gd->tilesets[ts].item);
		}
	}
	if (pl_pages && pl_pages[room])
		for (int k = 0; k < pl_n[room]; k++)
			pf_add_page(pl_pages[room][k]);
	for (int k = 0; k < r->ninsts; k++) {
		int o = r->insts[k].object;
		if (o >= 0 && o < gd->nobjects)
			pf_add_sprite(gd->objects[o].sprite);
	}
}

/* queues the current room's pages, then those of the rooms its doors lead to and of `extra`
 * (a room the level select has highlighted, or -1) */
static void pf_request(VM *vm, int extra)
{
	if (!pf || !g_render_enabled)
		return;
	pl_save();
	for (int i = 0; i < gd->npages; i++)
		pf[i].want = 0;
	pf_n = 0;
	pf_add_room(vm->room);
	for (Instance *in = vm->instances; in; in = in->next_all)
		if (!in->destroyed)
			pf_add_sprite(in->sprite_index);
	int own = pf_n;
	for (int k = 0; k < own; k++)
		pf[pf_list[k]].want = 2;   /* the room's own: not worth remembering */
	static int target_id = -2;
	if (target_id == -2)
		target_id = name_id(gd, "targetRoom", false);
	int next[8], nnext = 0;
	char names[160] = "";
	for (Instance *in = vm->instances; in && target_id >= 0 && nnext < 8; in = in->next_all) {
		RValue *v = in->destroyed ? NULL : vm_map_get(&in->hdr.vars, target_id);
		if (!v || !rv_is_number(*v))
			continue;
		int t = (int)rv_to_real(*v);
		bool seen = t < 0 || t >= gd->nrooms || t == vm->room;
		for (int k = 0; k < nnext && !seen; k++)
			seen = next[k] == t;
		if (seen)
			continue;
		next[nnext++] = t;
		size_t l = strlen(names);
		snprintf(names + l, sizeof names - l, "%s%s", l ? " " : "", gd->rooms[t].name);
	}
	if (extra >= 0 && extra < gd->nrooms && extra != vm->room && nnext < 8) {
		bool seen = false;
		for (int k = 0; k < nnext && !seen; k++)
			seen = next[k] == extra;
		if (!seen) {
			next[nnext++] = extra;
			size_t l = strlen(names);
			snprintf(names + l, sizeof names - l, "%s%s", l ? " " : "", gd->rooms[extra].name);
		}
	}
	for (int k = 0; k < nnext; k++)
		pf_add_room(next[k]);
	unsigned queued = 0, held = 0;
	PF_LOCK();
	for (int i = 0; i < gd->npages; i++) {
		if (pf[i].state == PF_QUEUED)
			pf[i].state = PF_NONE;
		/* memory for pages no longer wanted, or already textures */
		if (pf[i].state == PF_READY && (!pf[i].want || gtex[i].gfx)) {
			free(pf[i].px);
			pf[i].px = NULL;
			pf_held -= pf[i].bytes;
			pf[i].state = PF_NONE;
		}
	}
	pf_qhead = pf_qtail = 0;
	for (int k = 0; k < pf_n; k++) {
		int p = pf_list[k];
		if (pf[p].state == PF_READY || pf[p].state == PF_LOADING)
			held++;
		if (pf[p].state != PF_NONE || gtex[p].gfx || gtex[p].failed)
			continue;
		if ((pf_qtail + 1) % PF_QMAX == pf_qhead)
			break;
		pf[p].state = PF_QUEUED;
		pf_q[pf_qtail] = p;
		pf_qtail = (pf_qtail + 1) % PF_QMAX;
		queued++;
	}
	PF_UNLOCK();
	g_pf_queued += queued;
	fprintf(stderr, "[prefetch] %s: %d pages for the room, %d for %d next rooms (%s); %u queued, %u held; "
	        "so far %u of %u page loads read ahead\n", gd->rooms[vm->room].name, own, pf_n - own, nnext, names,
	        queued, held, g_pf_hits, (unsigned)g_page_load_n);
}

/* instance.c, when a room has started */
void draw_prefetch_room(VM *vm)
{
	pf_request(vm, -1);
}

/* levelselect.c: the highlighted level's first room */
void draw_prefetch_also(VM *vm, int room)
{
	pf_request(vm, room);
}

/* the PC's stand-in for the loader thread */
static void pf_frame(void)
{
#ifndef PT_VITA
	if (pf)
		pf_step();
#endif
}

const char *volatile g_diag_where;

static bool page_decode(int i)
{
	TexPage *pg = &gd->pages[i];
	g_diag_where = "page_decode: pack_read";
	uint8_t *px;
	uint32_t bytes;
	int h;
	if (gd->packed) {
		uint64_t r0 = plat_time_us();
		px = pf_take(i);
		pl_prefetched = px != NULL;
		if (!px)
			px = pack_read(gd, i);
		pl_read_us = plat_time_us() - r0;
		g_page_read_us += pl_read_us;
		if (!px)
			return false;
		bytes = pg->format == 1 ? (uint32_t)(pg->w * pg->h + 1024) : (uint32_t)(pg->w * pg->h * 4);
		g_diag_where = "page_decode: evict";
		uint64_t e0 = plat_time_us();
		unsigned ev0 = g_tex_evictions;
		evict_pages(bytes);
		pl_evicted = (int)(g_tex_evictions - ev0);
		uint64_t u0 = plat_time_us();
		pl_evict_us = u0 - e0;
		g_diag_where = "page_decode: upload";
		/* the buffer is handed over (with the render thread on, the upload happens there) */
		h = pg->format == 1 ? gfx_tex_create_p8_owned(pg->w, pg->h, px) : gfx_tex_create_owned(pg->w, pg->h, px);
		px = NULL;
		pl_up_us = plat_time_us() - u0;
	} else {
		px = page_pixels(gd, i);
		if (!px)
			return false;
		bytes = (uint32_t)(pg->w * pg->h * 4);
		evict_pages(bytes);
		h = gfx_tex_create_owned(pg->w, pg->h, px);
		px = NULL;
	}
	free(px);
	g_diag_where = NULL;
	gtex[i].gfx = h;
	gtex[i].bytes = bytes;
	if (h) {
		page_bytes += bytes;
		pages_loaded++;
	}
	return h != 0;
}

/* backend handle for a texture id, loading pages on first use */
static int tex_gfx(int id)
{
	if (id < 0 || id >= ngtex)
		return 0;
	GTex *t = &gtex[id];
	t->last_use = tex_frame;
	if (!t->gfx && t->page && !t->failed && g_render_enabled) {
		uint64_t t0 = plat_time_us();
		pl_read_us = pl_evict_us = pl_up_us = 0;
		pl_evicted = 0;
		pl_prefetched = false;
		if (!page_decode(id))
			t->failed = true;
		uint64_t dt = plat_time_us() - t0;
		g_page_load_us += dt;
		if (dt > 15000 && gd->packed)
			fprintf(stderr, "[pageload] page %d %dx%d %s: %.1f ms (read %.1f%s, evict %.1f for %d pages, upload %.1f)\n",
			        id, gd->pages[id].w, gd->pages[id].h, gd->pages[id].format == 1 ? "P8" : "RGBA", dt / 1000.0,
			        pl_read_us / 1000.0, pl_prefetched ? " prefetched" : "", pl_evict_us / 1000.0, pl_evicted,
			        pl_up_us / 1000.0);
		g_page_load_n++;
		g_page_load_px += (uint64_t)gd->pages[id].w * gd->pages[id].h;
		/* a page the room's own data did not name: remember it for the room */
		if (pf && pf[id].want != 2 && gvm)
			pl_learn(gvm->room, id);
	}
	return t->gfx;
}

static void textures_init(void)
{
	for (int i = 0; i < gd->npages; i++) {
		gtex_new(gd->pages[i].w, gd->pages[i].h, 0);
		gtex[i].page = true;
	}
}

static TexItem *item_get(int idx)
{
	return (idx >= 0 && idx < gd->nitems) ? &gd->items[idx] : NULL;
}

static int item_new(void)
{
	if (gd->nitems == gd->cap_items) {
		gd->cap_items = gd->cap_items ? gd->cap_items * 2 : 1024;
		gd->items = realloc(gd->items, gd->cap_items * sizeof(TexItem));
	}
	memset(&gd->items[gd->nitems], 0, sizeof(TexItem));
	return gd->nitems++;
}

/* ============================================================ draw state */

static double draw_alpha = 1;
static uint32_t draw_color = 0xffffff;
static int draw_font = -1, draw_halign, draw_valign;
static int cur_shader = -1;       /* GameMaker shader index */
static bool tex_filter;

static uint32_t rgba(uint32_t bgr, double a)
{
	int ia = (int)(a * 255 + 0.5);
	if (ia < 0) ia = 0;
	if (ia > 255) ia = 255;
	return (bgr & 0xffffff) | ((uint32_t)ia << 24);
}

static uint32_t lerp_col(uint32_t a, uint32_t b, double t)
{
	uint32_t out = 0;
	for (int s = 0; s < 32; s += 8) {
		double x = ((a >> s) & 255) * (1 - t) + ((b >> s) & 255) * t;
		out |= (uint32_t)(int)(x + 0.5) << s;
	}
	return out;
}

/* current projection (so surface targets can restore it) */
typedef struct { float l, t, r, b; } Proj;
static Proj cur_proj;

static void set_proj(float l, float t, float r, float b)
{
	cur_proj = (Proj){ l, t, r, b };
	gfx_set_projection(l, t, r, b);
}

/* ------------------------------------------------------------ primitives */

/* Emits a textured quad. Corners are given clockwise from top-left. */
static void emit_quad(int tex, const double *xs, const double *ys, float u0, float v0, float u1, float v1,
                      const uint32_t *cols)
{
	GfxVert q[6];
	float us[4] = { u0, u1, u1, u0 }, vs[4] = { v0, v0, v1, v1 };
	static const int order[6] = { 0, 1, 2, 0, 2, 3 };
	for (int i = 0; i < 6; i++) {
		int k = order[i];
		q[i] = (GfxVert){ (float)xs[k], (float)ys[k], us[k], vs[k], cols[k] };
	}
	gfx_draw(tex, GFX_TRIANGLES, q, 6);
}

/* Draws the local rectangle (l,t)-(r,b) of a texture region, scaled, rotated
 * (degrees, counter-clockwise) and moved to (x, y). */
/* The text layer of languages with their own fonts: the game draws text into a screen-sized
 * surface and puts that on the screen with shd_outline (ten texture reads per pixel; about
 * 22 ms for a full screen on the Vita, twice per frame in the pause menu). cov remembers which
 * 8x8 squares of the surface text has touched since it was cleared, so draw_surf can leave
 * out the empty rest: it would only add fully transparent pixels. */
#define COV_W 128
#define COV_H 72
static struct { int surf; bool valid; uint8_t c[COV_H][COV_W]; } cov = { -1, false, { { 0 } } };
static int cur_target_surf = -1;   /* -1 = window */

static void cov_text(double l, double t, double r, double b)
{
	/* the outline reaches 2 pixels; one more for rounding */
	int x0 = (int)floor(l - 3) >> 3, x1 = (int)ceil(r + 3) >> 3;
	int y0 = (int)floor(t - 3) >> 3, y1 = (int)ceil(b + 3) >> 3;
	if (x0 < 0)
		x0 = 0;
	if (x1 >= COV_W)
		x1 = COV_W - 1;
	for (int y = y0 < 0 ? 0 : y0; y <= y1 && y < COV_H && x0 <= x1; y++)
		memset(&cov.c[y][x0], 1, (size_t)(x1 - x0 + 1));
}

static void quad_tf(int gtex_id, int sx, int sy, int sw, int sh,
                    double l, double t, double r, double b,
                    double x, double y, double xs, double ys, double rot, const uint32_t *cols)
{
	int tex = tex_gfx(gtex_id);
	if (gtex_id >= 0 && !tex)
		return;
	float tw = gtex_id >= 0 ? (float)gtex[gtex_id].w : 1, th = gtex_id >= 0 ? (float)gtex[gtex_id].h : 1;
	double lx[4] = { l, r, r, l }, ly[4] = { t, t, b, b };
	double px[4], py[4];
	double c = 1, s = 0;
	if (rot != 0) {
		double a = rot * M_PI / 180;
		c = cos(a);
		s = sin(a);
	}
	for (int i = 0; i < 4; i++) {
		double ax = lx[i] * xs, ay = ly[i] * ys;
		px[i] = x + ax * c + ay * s;
		py[i] = y - ax * s + ay * c;
	}
	if (cov.valid && cur_target_surf == cov.surf)
		cov_text(fmin(fmin(px[0], px[1]), fmin(px[2], px[3])), fmin(fmin(py[0], py[1]), fmin(py[2], py[3])),
		         fmax(fmax(px[0], px[1]), fmax(px[2], px[3])), fmax(fmax(py[0], py[1]), fmax(py[2], py[3])));
	emit_quad(tex, px, py, sx / tw, sy / th, (sx + sw) / tw, (sy + sh) / th, cols);
}

static void fill_tri(double x1, double y1, double x2, double y2, double x3, double y3,
                     uint32_t c1, uint32_t c2, uint32_t c3)
{
	GfxVert v[3] = {
		{ (float)x1, (float)y1, 0, 0, c1 },
		{ (float)x2, (float)y2, 0, 0, c2 },
		{ (float)x3, (float)y3, 0, 0, c3 },
	};
	gfx_draw(0, GFX_TRIANGLES, v, 3);
}

static void line_w(double x1, double y1, double x2, double y2, double w, uint32_t c1, uint32_t c2)
{
	double dx = x2 - x1, dy = y2 - y1, len = sqrt(dx * dx + dy * dy);
	if (len <= 0)
		return;
	double nx = -dy / len * w / 2, ny = dx / len * w / 2;
	fill_tri(x1 + nx, y1 + ny, x2 + nx, y2 + ny, x2 - nx, y2 - ny, c1, c2, c2);
	fill_tri(x1 + nx, y1 + ny, x2 - nx, y2 - ny, x1 - nx, y1 - ny, c1, c2, c1);
}

static void rect_cols(double x1, double y1, double x2, double y2, const uint32_t *c, bool outline)
{
	if (x1 > x2) { double k = x1; x1 = x2; x2 = k; }
	if (y1 > y2) { double k = y1; y1 = y2; y2 = k; }
	if (outline) {
		line_w(x1, y1 + 0.5, x2 + 1, y1 + 0.5, 1, c[0], c[1]);
		line_w(x2 + 0.5, y1, x2 + 0.5, y2 + 1, 1, c[1], c[2]);
		line_w(x2 + 1, y2 + 0.5, x1, y2 + 0.5, 1, c[2], c[3]);
		line_w(x1 + 0.5, y2 + 1, x1 + 0.5, y1, 1, c[3], c[0]);
		return;
	}
	/* filled rectangles stop at x2/y2 (unlike outlines, which include them):
	 * Pizza Tower's off-room borders, draw_rectangle(-50, -50, 0, h + 50),
	 * must not cover column 0 */
	double xs[4] = { x1, x2, x2, x1 }, ys[4] = { y1, y1, y2, y2 };
	emit_quad(0, xs, ys, 0, 0, 1, 1, c);
}

/* ============================================================== sprites */

static Sprite *spr_get(int64_t i)
{
	return (i >= 0 && i < gd->nsprites) ? &gd->sprites[i] : NULL;
}

static int frame_of(Sprite *s, double sub)
{
	if (s->nframes <= 0)
		return -1;
	int f = (int)floor(sub);
	f %= s->nframes;
	if (f < 0)
		f += s->nframes;
	return s->frames[f];
}

/* Draws the region (u0,v0)-(u1,v1) of a sprite frame's full box onto the
 * local rectangle (x0,y0)-(x1,y1); x0 > x1 or y0 > y1 mirror the region.
 * The parts outside the trimmed image are left out. */
static void blit_box(const TexItem *it, double u0, double v0, double u1, double v1,
                     double x0, double y0, double x1, double y1,
                     double x, double y, double xs, double ys, double rot, const uint32_t *cols)
{
	double cu0 = fmax(u0, it->tx), cv0 = fmax(v0, it->ty);
	double cu1 = fmin(u1, it->tx + it->tw), cv1 = fmin(v1, it->ty + it->th);
	if (cu1 <= cu0 || cv1 <= cv0)
		return;
	double fx = (x1 - x0) / (u1 - u0), fy = (y1 - y0) / (v1 - v0);
	double kx = (double)it->sw / it->tw, ky = (double)it->sh / it->th;
	int sx = it->sx + (int)lround((cu0 - it->tx) * kx), sy = it->sy + (int)lround((cv0 - it->ty) * ky);
	int sw = (int)lround((cu1 - cu0) * kx), sh = (int)lround((cv1 - cv0) * ky);
	quad_tf(it->tex, sx, sy, sw, sh, x0 + (cu0 - u0) * fx, y0 + (cv0 - v0) * fy,
	        x0 + (cu1 - u0) * fx, y0 + (cv1 - v0) * fy, x, y, xs, ys, rot, cols);
}

/* splits a destination span of length dl into source-sized tiles for one
 * nine-slice tile mode; returns the tile count, filling the source and
 * destination ranges of each tile */
static int ns_tiles(int mode, double s0, double sl, double d0, double dl,
                    double *ts0, double *ts1, double *td0, double *td1, int max)
{
	if (mode == 4 || sl <= 0 || dl <= 0)
		return 0;
	if (mode == 0) {
		ts0[0] = s0; ts1[0] = s0 + sl; td0[0] = d0; td1[0] = d0 + dl;
		return 1;
	}
	int n = 0;
	for (double p = 0; p < dl - 1e-6 && n < max; p += sl, n++) {
		double len = fmin(sl, dl - p);
		if (mode == 3 && len < sl)
			break;
		if (mode == 2 && (n & 1)) {
			/* mirrored tile: the source runs backwards from its end */
			ts0[n] = s0 + sl - len; ts1[n] = s0 + sl;
			td0[n] = d0 + p + len; td1[n] = d0 + p;
		} else {
			ts0[n] = s0; ts1[n] = s0 + len;
			td0[n] = d0 + p; td1[n] = d0 + p + len;
		}
	}
	return n;
}

/* GameMaker nine-slice: the borders keep their pixel size, the edges and
 * the centre fill the scaled box by their tile modes. */
static void draw_nineslice(const Sprite *s, const TexItem *it, double x, double y, double xs, double ys,
                           double rot, const uint32_t *cols)
{
	double W = s->width * fabs(xs), H = s->height * fabs(ys);
	if (W <= 0 || H <= 0)
		return;
	double sx = xs < 0 ? -1 : 1, sy = ys < 0 ? -1 : 1;
	double L = s->ns_border[0], T = s->ns_border[1], R = s->ns_border[2], B = s->ns_border[3];
	/* borders shrink together when the box is smaller than they are */
	if (L + R > W) { double k = W / (L + R); L *= k; R *= k; }
	if (T + B > H) { double k = H / (T + B); T *= k; B *= k; }
	double ox = -s->origin_x * fabs(xs), oy = -s->origin_y * fabs(ys);
	double bl = s->ns_border[0], bt = s->ns_border[1], br = s->ns_border[2], bb = s->ns_border[3];
	double scol[3][2] = { { 0, bl }, { bl, s->width - bl - br }, { s->width - br, br } };
	double srow[3][2] = { { 0, bt }, { bt, s->height - bt - bb }, { s->height - bb, bb } };
	double dcol[3][2] = { { ox, L }, { ox + L, W - L - R }, { ox + W - R, R } };
	double drow[3][2] = { { oy, T }, { oy + T, H - T - B }, { oy + H - B, B } };
	enum { MAXT = 256 };
	static double a0[MAXT], a1[MAXT], b0[MAXT], b1[MAXT], c0[MAXT], c1[MAXT], e0[MAXT], e1[MAXT];
	for (int r = 0; r < 3; r++)
		for (int c = 0; c < 3; c++) {
			/* tile mode along x and along y; corners and the fixed axis
			 * of the edges are drawn at border size */
			int mx = 0, my = 0;
			if (r == 1 && c == 1)
				mx = my = s->ns_mode[4];
			else if (r == 1)
				my = s->ns_mode[c == 0 ? 0 : 2];
			else if (c == 1)
				mx = s->ns_mode[r == 0 ? 1 : 3];
			if (mx == 4 || my == 4)
				continue;
			int nx = ns_tiles(mx, scol[c][0], scol[c][1], dcol[c][0], dcol[c][1], a0, a1, b0, b1, MAXT);
			int ny = ns_tiles(my, srow[r][0], srow[r][1], drow[r][0], drow[r][1], c0, c1, e0, e1, MAXT);
			for (int j = 0; j < ny; j++)
				for (int i = 0; i < nx; i++)
					blit_box(it, a0[i], c0[j], a1[i], c1[j], b0[i], e0[j], b1[i], e1[j], x, y, sx, sy, rot, cols);
		}
}

/* ---- pictures loaded from files (sprite_add): the translated pictures of lang/graphics, up to
 * 2048x2048 each and four for a language. Whole, they would take 64 MB as RGBA. They are cut
 * into tiles instead: an empty tile takes nothing, and one with up to 256 colours (nearly all)
 * is stored as 8-bit indices. Each tile carries a border of its neighbours' pixels, so
 * filtering (the game's texture filter option) shows no seams. */
enum { BIG_T = 254 };
typedef struct BigPic { int cols, rows, *tile; } BigPic;   /* gtex ids, 0 = empty */
typedef struct {
	BigPic *b;
	int w, h, bottom;      /* bottom: picture row of the strip's last row + 1 */
	uint32_t *strip;       /* BIG_T + 2 rows of w + 2 pixels, the first is row * BIG_T - 1 */
	int row;
	size_t bytes;
} BigLoad;

static int big_tile(const uint32_t *px, int stride, int w, int h, size_t *bytes)
{
	uint32_t pal[256] = { 0 }, keys[1024];
	uint8_t vals[1024];
	bool used[1024] = { false }, any = false;
	int n = 0, tw = (w + 7) & ~7, th = (h + 7) & ~7;
	uint8_t *buf = calloc(1, 1024 + (size_t)tw * th);
	if (!buf)
		return 0;
	uint32_t last = 0;
	int lastv = -1;
	for (int y = 0; y < h && n <= 256; y++)
		for (int x = 0; x < w; x++) {
			uint32_t c = px[(size_t)y * stride + x];
			if (lastv < 0 || c != last) {
				uint32_t k = (c * 0x9E3779B1u) >> 22;
				while (used[k] && keys[k] != c)
					k = (k + 1) & 1023;
				if (!used[k]) {
					if (n == 256) {
						n++;
						break;
					}
					used[k] = true;
					keys[k] = c;
					vals[k] = (uint8_t)n;
					pal[n++] = c;
				}
				if (c >> 24)
					any = true;
				last = c;
				lastv = vals[k];
			}
			buf[1024 + (size_t)y * tw + x] = (uint8_t)lastv;
		}
	int g = 0;
	if (n > 256) {
		free(buf);
		uint32_t *full = calloc((size_t)tw * th, 4);
		if (!full)
			return 0;
		for (int y = 0; y < h; y++)
			memcpy(full + (size_t)y * tw, px + (size_t)y * stride, (size_t)w * 4);
		g = gfx_tex_create_owned(tw, th, full);
		*bytes += (size_t)tw * th * 4;
	} else if (any) {
		memcpy(buf, pal, 1024);
		g = gfx_tex_create_p8_owned(tw, th, buf);
		*bytes += (size_t)tw * th + 1024;
	} else {
		free(buf);
	}
	return g ? gtex_new(tw, th, g) : 0;
}

static void big_row(void *user, int y, const uint8_t *rgba)
{
	BigLoad *L = user;
	int stride = L->w + 2, at = y - (L->row * BIG_T - 1);   /* line in the strip */
	uint32_t *d = L->strip + (size_t)at * stride;
	memcpy(d + 1, rgba, (size_t)L->w * 4);
	for (int x = 1; x <= L->w; x++)
		d[x] = d[x] >> 24 ? d[x] : 0;
	bool end = y == L->h - 1;
	if (at != BIG_T + 1 && !end)
		return;
	int lines = at + 1;
	if (end && at <= BIG_T)
		memset(L->strip + (size_t)lines++ * stride, 0, (size_t)stride * 4);
	for (int c = 0; c < L->b->cols; c++) {
		int x = c * BIG_T, w = L->w - x < BIG_T ? L->w - x : BIG_T;
		L->b->tile[L->row * L->b->cols + c] = big_tile(L->strip + x, stride, w + 2, lines, &L->bytes);
	}
	L->row++;
	memmove(L->strip, L->strip + (size_t)BIG_T * stride, (size_t)stride * 2 * 4);
	if (end && L->row < L->b->rows) {   /* the last line is the only one of its row */
		memset(L->strip + (size_t)2 * stride, 0, (size_t)stride * 4);
		for (int c = 0; c < L->b->cols; c++) {
			int x = c * BIG_T, w = L->w - x < BIG_T ? L->w - x : BIG_T;
			L->b->tile[L->row * L->b->cols + c] = big_tile(L->strip + x, stride, w + 2, 3, &L->bytes);
		}
		L->row++;
	}
}

static void big_free(BigPic *b)
{
	for (int i = 0; i < b->cols * b->rows; i++)
		if (b->tile[i]) {
			gfx_tex_free(gtex[b->tile[i]].gfx);
			gtex[b->tile[i]].gfx = 0;
		}
	free(b->tile);
	free(b);
}

static BigPic *big_load(uint8_t *png, size_t len, int w, int h, size_t *bytes)
{
	BigPic *b = calloc(1, sizeof *b);
	if (!b)
		return NULL;
	b->cols = (w + BIG_T - 1) / BIG_T;
	b->rows = (h + BIG_T - 1) / BIG_T;
	b->tile = calloc((size_t)b->cols * b->rows, sizeof(int));
	BigLoad L = { .b = b, .w = w, .h = h };
	L.strip = calloc((size_t)(w + 2) * (BIG_T + 2), 4);
	bool ok = b->tile && L.strip && png_rows(png, len, big_row, &L);
	free(L.strip);
	*bytes = L.bytes;
	if (!ok) {
		b->cols = b->tile ? b->cols : 0;
		big_free(b);
		return NULL;
	}
	return b;
}

/* the pattern shader works out where in the sprite it is from the texture coordinates and this
 * uniform, set for the whole picture: it is converted for each tile */
static int spr_uvs_loc = -1;
static float spr_uvs[4];

/* the region (sx, sy, sw, sh) of the picture onto the local rectangle (l, t)-(r, b) */
static void draw_big(const GTex *g, double sx, double sy, double sw, double sh, double l, double t, double r, double b,
                     double x, double y, double xs, double ys, double rot, const uint32_t *cols)
{
	const BigPic *p = g->big;
	if (sw <= 0 || sh <= 0 || sx < 0 || sy < 0)
		return;
	double fx = (r - l) / sw, fy = (b - t) / sh, W = g->w, H = g->h;
	bool uvs = cur_shader >= 0 && spr_uvs_loc >= 0, changed = false;
	for (int j = (int)(sy / BIG_T); j < p->rows && j * BIG_T < sy + sh; j++)
		for (int i = (int)(sx / BIG_T); i < p->cols && i * BIG_T < sx + sw; i++) {
			int tile = p->tile[j * p->cols + i];
			if (!tile)
				continue;
			double x0 = fmax(sx, i * BIG_T), x1 = fmin(sx + sw, (i + 1) * BIG_T);
			double y0 = fmax(sy, j * BIG_T), y1 = fmin(sy + sh, (j + 1) * BIG_T);
			if (uvs) {
				double tw = gtex[tile].w, th = gtex[tile].h, ox = i * BIG_T - 1, oy = j * BIG_T - 1;
				float v[4] = { (float)((spr_uvs[0] * W - ox) / tw), (float)((spr_uvs[1] * H - oy) / th),
				               (float)((spr_uvs[2] * W - ox) / tw), (float)((spr_uvs[3] * H - oy) / th) };
				gfx_uniform_f(spr_uvs_loc, 4, v);
				changed = true;
			}
			quad_tf(tile, (int)x0 - i * BIG_T + 1, (int)y0 - j * BIG_T + 1, (int)(x1 - x0), (int)(y1 - y0),
			        l + (x0 - sx) * fx, t + (y0 - sy) * fy, l + (x1 - sx) * fx, t + (y1 - sy) * fy, x, y, xs, ys, rot, cols);
		}
	if (changed)
		gfx_uniform_f(spr_uvs_loc, 4, spr_uvs);
}

static const GTex *big_of(const TexItem *it)
{
	return it->tex >= gd->npages && it->tex < ngtex && gtex[it->tex].big ? &gtex[it->tex] : NULL;
}

void draw_sprite_ext_(int spr, double sub, double x, double y, double xs, double ys, double rot,
                      uint32_t col, double alpha)
{
	Sprite *s = spr_get(spr);
	if (!s)
		return;
	TexItem *it = item_get(frame_of(s, sub));
	if (!it || it->tw <= 0)
		return;
	uint32_t c = rgba(col, alpha), cols[4] = { c, c, c, c };
	if (s->nineslice) {
		draw_nineslice(s, it, x, y, xs, ys, rot, cols);
		return;
	}
	double l = it->tx - s->origin_x, t = it->ty - s->origin_y;
	const GTex *big = big_of(it);
	if (big) {
		draw_big(big, 0, 0, it->tw, it->th, l, t, l + it->tw, t + it->th, x, y, xs, ys, rot, cols);
		return;
	}
	quad_tf(it->tex, it->sx, it->sy, it->sw, it->sh, l, t, l + it->tw, t + it->th, x, y, xs, ys, rot, cols);
}

/* draws the region (left, top, w, h) of the sprite's full box with its
 * top-left corner at (x, y) */
static void draw_sprite_part_(int spr, double sub, double left, double top, double w, double h,
                              double x, double y, double xs, double ys, const uint32_t *cols)
{
	Sprite *s = spr_get(spr);
	if (!s)
		return;
	TexItem *it = item_get(frame_of(s, sub));
	if (!it || it->tw <= 0)
		return;
	/* clip the requested region against the trimmed image */
	double l = fmax(left, it->tx), t = fmax(top, it->ty);
	double r = fmin(left + w, it->tx + it->tw), b = fmin(top + h, it->ty + it->th);
	if (r <= l || b <= t)
		return;
	double kx = (double)it->sw / it->tw, ky = (double)it->sh / it->th;
	int sx = it->sx + (int)((l - it->tx) * kx), sy = it->sy + (int)((t - it->ty) * ky);
	int sw = (int)((r - l) * kx), sh = (int)((b - t) * ky);
	const GTex *big = big_of(it);
	if (big) {
		draw_big(big, sx, sy, sw, sh, l - left, t - top, r - left, b - top, x, y, xs, ys, 0, cols);
		return;
	}
	quad_tf(it->tex, sx, sy, sw, sh, l - left, t - top, r - left, b - top, x, y, xs, ys, 0, cols);
}

/* tiles a sprite over the current projection rectangle */
static void draw_sprite_tiled_(int spr, double sub, double x, double y, double xs, double ys, uint32_t col, double alpha,
                               bool htile, bool vtile)
{
	Sprite *s = spr_get(spr);
	if (!s || s->width <= 0 || s->height <= 0)
		return;
	double w = s->width * fabs(xs), h = s->height * fabs(ys);
	if (w < 1 || h < 1)
		return;
	double vl = fmin(cur_proj.l, cur_proj.r), vr = fmax(cur_proj.l, cur_proj.r);
	double vt = fmin(cur_proj.t, cur_proj.b), vb = fmax(cur_proj.t, cur_proj.b);
	double x0 = x, y0 = y;
	double ox = s->origin_x * xs, oy = s->origin_y * ys;
	if (htile) x0 = x - ox - ceil((x - ox - vl) / w) * w + ox;
	if (vtile) y0 = y - oy - ceil((y - oy - vt) / h) * h + oy;
	int nx = htile ? (int)ceil((vr - (x0 - ox)) / w) + 1 : 1;
	int ny = vtile ? (int)ceil((vb - (y0 - oy)) / h) + 1 : 1;
	if (nx > 4096 || ny > 4096)
		return;
	for (int j = 0; j < ny; j++)
		for (int i = 0; i < nx; i++)
			draw_sprite_ext_(spr, sub, x0 + i * w, y0 + j * h, xs, ys, 0, col, alpha);
}

/* ================================================================ fonts */

typedef struct { int ch, frame; } CharMap;

typedef struct {
	bool used;
	bool sprite_font;
	int def;              /* FONT chunk index */
	int sprite;           /* sprite fonts */
	CharMap *map;
	int nmap;
	bool prop;
	int sep;
	int line_h;
	int big;              /* sprite fonts: widest glyph, the advance of unmapped characters */
	struct TFont *t;      /* fonts from a .ttf file (font_add) */
} RFont;

static RFont *fonts;
static int nfonts, cap_fonts;

static int font_new(void)
{
	for (int i = 0; i < nfonts; i++)
		if (!fonts[i].used)
			return i;
	if (nfonts == cap_fonts) {
		cap_fonts = cap_fonts ? cap_fonts * 2 : 32;
		fonts = realloc(fonts, cap_fonts * sizeof(RFont));
	}
	return nfonts++;
}

static void fonts_init(void)
{
	for (int i = 0; i < gd->nfonts; i++) {
		int f = font_new();
		RFont *F = &fonts[f];
		memset(F, 0, sizeof(*F));
		F->used = true;
		F->def = i;
		FontDef *d = &gd->fonts[i];
		for (int g = 0; g < d->nglyphs; g++)
			if (d->glyphs[g].h > F->line_h)
				F->line_h = d->glyphs[g].h;
	}
}

static int cmp_charmap(const void *a, const void *b)
{
	return ((const CharMap *)a)->ch - ((const CharMap *)b)->ch;
}

static int utf8_next(const char **p)
{
	const uint8_t *s = (const uint8_t *)*p;
	int c = *s++;
	if (c >= 0xf0 && s[0] && s[1] && s[2]) { c = ((c & 7) << 18) | ((s[0] & 63) << 12) | ((s[1] & 63) << 6) | (s[2] & 63); s += 3; }
	else if (c >= 0xe0 && s[0] && s[1]) { c = ((c & 15) << 12) | ((s[0] & 63) << 6) | (s[1] & 63); s += 2; }
	else if (c >= 0xc0 && s[0]) { c = ((c & 31) << 6) | (s[0] & 63); s += 1; }
	*p = (const char *)s;
	return c;
}

static const Glyph *def_glyph(FontDef *d, int ch)
{
	int lo = 0, hi = d->nglyphs - 1;
	while (lo <= hi) {
		int mid = (lo + hi) / 2;
		if (d->glyphs[mid].ch == ch) return &d->glyphs[mid];
		if (d->glyphs[mid].ch < ch) lo = mid + 1; else hi = mid - 1;
	}
	return NULL;
}

static int sprite_glyph(RFont *F, int ch)
{
	int lo = 0, hi = F->nmap - 1;
	while (lo <= hi) {
		int mid = (lo + hi) / 2;
		if (F->map[mid].ch == ch) return F->map[mid].frame;
		if (F->map[mid].ch < ch) lo = mid + 1; else hi = mid - 1;
	}
	return -1;
}

/* ---- fonts from .ttf files: font_add, for the languages with other letters. Characters are
 * drawn into 256x256 pages the first time a text has them. The rows that changed are written to
 * the page's texture before the text is drawn (tfont_ready). The texture itself is never
 * replaced: doing that while it was in use made Vita3K stop. */
typedef struct { int ch, page, yoff; Glyph g; } TGlyph;   /* ch -1 = free slot; page -1 = blank */
typedef struct TFont {
	Ttf *ttf;
	char path[256];
	double size;          /* in points */
	float scale;
	int ascent;
	bool aa;
	TGlyph *tab;          /* hash table */
	int cap, n;
	struct { uint8_t *px; int item, y0, y1; } page[64];   /* y0..y1: rows not on the GPU yet */
	int npages, px, py, rowh;
} TFont;
enum { TPAGE = 256 };
static bool font_aa = true;   /* font_add_enable_aa */

static TGlyph *tfont_slot(TFont *t, int ch)
{
	uint32_t k = ((uint32_t)ch * 0x9E3779B1u >> 8) & (uint32_t)(t->cap - 1);
	while (t->tab[k].ch != -1 && t->tab[k].ch != ch)
		k = (k + 1) & (uint32_t)(t->cap - 1);
	return &t->tab[k];
}

static const TGlyph *tfont_glyph(TFont *t, int ch)
{
	TGlyph *e = tfont_slot(t, ch);
	if (e->ch == ch)
		return e;
	if ((t->n + 1) * 2 > t->cap) {
		TGlyph *old = t->tab;
		int oc = t->cap;
		TGlyph *nt = malloc((size_t)oc * 2 * sizeof *nt);
		if (!nt)
			return e;
		t->cap = oc * 2;
		t->tab = nt;
		for (int i = 0; i < t->cap; i++)
			nt[i].ch = -1;
		for (int i = 0; i < oc; i++)
			if (old[i].ch != -1)
				*tfont_slot(t, old[i].ch) = old[i];
		free(old);
		e = tfont_slot(t, ch);
	}
	t->n++;
	memset(e, 0, sizeof *e);
	e->ch = ch;
	e->page = -1;
	int gi = ttf_glyph(t->ttf, ch);
	bool missing = !gi;
	if (missing)
		gi = ttf_glyph(t->ttf, ' ');
	e->g.ch = ch;
	e->g.shift = (int)lround(ttf_advance(t->ttf, gi) * t->scale);
	if (missing)
		return e;
	int x, y, w, h;
	uint8_t *px = ttf_render(t->ttf, gi, t->scale, &x, &y, &w, &h);
	if (!px)
		return e;
	if (w + 2 > TPAGE || h + 2 > TPAGE) {
		free(px);
		return e;
	}
	if (!t->npages || t->px + w + 1 > TPAGE) {
		t->px = 1;
		t->py += t->rowh;
		t->rowh = 0;
	}
	if (!t->npages || t->py + h + 1 > TPAGE) {
		uint8_t *p = t->npages < 64 ? calloc(TPAGE, TPAGE) : NULL;
		if (!p) {
			free(px);
			return e;
		}
		int it = item_new();
		gd->items[it] = (TexItem){ 0, 0, TPAGE, TPAGE, 0, 0, TPAGE, TPAGE, TPAGE, TPAGE, gtex_new(TPAGE, TPAGE, 0) };
		t->page[t->npages].px = p;
		t->page[t->npages].item = it;
		t->npages++;
		t->px = t->py = 1;
		t->rowh = 0;
	}
	e->page = t->npages - 1;
	uint8_t *dst = t->page[e->page].px + t->py * TPAGE + t->px;
	for (int j = 0; j < h; j++)
		for (int i = 0; i < w; i++) {
			uint8_t v = px[j * w + i];
			dst[j * TPAGE + i] = t->aa ? v : v >= 128 ? 255 : 0;
		}
	free(px);
	if (t->page[e->page].y1 == t->page[e->page].y0)
		t->page[e->page].y0 = t->py;
	if (t->py + h > t->page[e->page].y1)
		t->page[e->page].y1 = t->py + h;
	e->g.x = t->px;
	e->g.y = t->py;
	e->g.w = w;
	e->g.h = h;
	e->g.offset = x;
	e->yoff = t->ascent + y;
	t->px += w + 1;
	if (h + 1 > t->rowh)
		t->rowh = h + 1;
	return e;
}

/* makes the characters of a text ready: no page changes while it is being drawn */
static void tfont_ready(RFont *F, const char *text)
{
	if (!F || !F->t)
		return;
	TFont *t = F->t;
	while (*text)
		tfont_glyph(t, utf8_next(&text));
	for (int i = 0; i < t->npages; i++) {
		if (t->page[i].y0 == t->page[i].y1 || !g_render_enabled)
			continue;
		GTex *g = &gtex[gd->items[t->page[i].item].tex];
		if (g->gfx) {
			int y = t->page[i].y0, h = t->page[i].y1 - y;
			uint8_t *rows = malloc((size_t)h * TPAGE);
			if (rows) {
				memcpy(rows, t->page[i].px + y * TPAGE, (size_t)h * TPAGE);
				gfx_tex_rows_p8(g->gfx, y, h, rows);
				t->page[i].y0 = t->page[i].y1 = 0;
			}
			continue;
		}
		uint8_t *buf = malloc(1024 + TPAGE * TPAGE);
		if (!buf)
			continue;
		for (int k = 0; k < 256; k++) {
			const uint8_t c[4] = { 255, 255, 255, (uint8_t)k };
			memcpy(buf + k * 4, c, 4);
		}
		memcpy(buf + 1024, t->page[i].px, TPAGE * TPAGE);
		g->gfx = gfx_tex_create_p8_owned(TPAGE, TPAGE, buf);
		t->page[i].y0 = t->page[i].y1 = 0;
	}
}

static void tfont_free(TFont *t)
{
	for (int i = 0; i < t->npages; i++) {
		GTex *g = &gtex[gd->items[t->page[i].item].tex];
		if (g->gfx)
			gfx_tex_free(g->gfx);
		g->gfx = 0;
		free(t->page[i].px);
	}
	bool shared = false;
	for (int i = 0; i < nfonts; i++)
		if (fonts[i].used && fonts[i].t && fonts[i].t != t && fonts[i].t->ttf == t->ttf)
			shared = true;
	if (!shared)
		ttf_close(t->ttf);
	free(t->tab);
	free(t);
}

static RFont *font_cur(void)
{
	if (draw_font >= 0 && draw_font < nfonts && fonts[draw_font].used)
		return &fonts[draw_font];
	return nfonts > 0 && fonts[0].used ? &fonts[0] : NULL;
}

/* advance width of one character */
static double glyph_adv(RFont *F, int ch)
{
	if (!F)
		return 8;
	if (F->sprite_font) {
		Sprite *s = spr_get(F->sprite);
		if (!s)
			return 0;
		int f = sprite_glyph(F, ch);
		if (f < 0 || f >= s->nframes)
			return F->big + F->sep;   /* space and unmapped characters, as GameMaker does */
		if (!F->prop)
			return s->width + F->sep;
		TexItem *it = item_get(s->frames[f]);
		return (it ? it->tw : s->width) + F->sep;
	}
	if (F->t)
		return tfont_glyph(F->t, ch)->g.shift;
	FontDef *d = &gd->fonts[F->def];
	const Glyph *g = def_glyph(d, ch);
	if (!g)
		g = def_glyph(d, ' ');
	return g ? g->shift : 0;
}

static double line_width(RFont *F, const char *s, const char *end)
{
	double w = 0;
	while (s < end) {
		int ch = utf8_next(&s);
		w += glyph_adv(F, ch);
	}
	return w;
}

static int font_line_h(RFont *F)
{
	if (!F)
		return 16;
	if (F->sprite_font) {
		Sprite *s = spr_get(F->sprite);
		return s ? s->height : 16;
	}
	return F->line_h;
}

/* Splits text into lines (by newline, and by max width when > 0). */
typedef struct { const char *s, *e; } Line;

static int layout(RFont *F, const char *text, double maxw, Line **out)
{
	int n = 0, cap = 8;
	Line *L = malloc(cap * sizeof(Line));
	const char *p = text;
	for (;;) {
		const char *e = p;
		while (*e && *e != '\n' && *e != '\r')
			e++;
		/* word wrap */
		const char *ls = p;
		while (maxw > 0 && line_width(F, ls, e) > maxw) {
			const char *cut = NULL, *q = ls;
			double w = 0;
			while (q < e) {
				const char *qq = q;
				int ch = utf8_next(&qq);
				w += glyph_adv(F, ch);
				if (w > maxw && cut)
					break;
				if (ch == ' ')
					cut = q;
				q = qq;
			}
			if (!cut || q >= e)
				break;
			if (n == cap) L = realloc(L, (cap *= 2) * sizeof(Line));
			L[n++] = (Line){ ls, cut };
			ls = cut + 1;
		}
		if (n == cap) L = realloc(L, (cap *= 2) * sizeof(Line));
		L[n++] = (Line){ ls, e };
		if (!*e)
			break;
		if (*e == '\r' && e[1] == '\n')
			e++;
		p = e + 1;
	}
	*out = L;
	return n;
}

static bool one_line(const char *text)
{
	for (; *text; text++)
		if (*text == '\n' || *text == '\r')
			return false;
	return true;
}

static void text_size(const char *text, double sep, double maxw, double *w, double *h)
{
	RFont *F = font_cur();
	if (maxw <= 0 && one_line(text)) {
		*w = line_width(F, text, text + strlen(text));
		*h = sep > 0 ? sep : font_line_h(F);
		return;
	}
	Line *L;
	int n = layout(F, text, maxw, &L);
	double lh = sep > 0 ? sep : font_line_h(F);
	*w = 0;
	for (int i = 0; i < n; i++)
		*w = fmax(*w, line_width(F, L[i].s, L[i].e));
	*h = n * lh;
	free(L);
}

/* draws one glyph with its top-left at local (gx, gy) of the text block */
static void draw_glyph(RFont *F, int ch, double gx, double gy, double x, double y, double xs, double ys, double rot,
                       const uint32_t *cols)
{
	if (F->sprite_font) {
		Sprite *s = spr_get(F->sprite);
		int f = sprite_glyph(F, ch);
		if (!s || f < 0 || f >= s->nframes)
			return;
		TexItem *it = item_get(s->frames[f]);
		if (!it || it->tw <= 0)
			return;
		/* proportional fonts drop the horizontal trim offset. The sprite origin is not
		 * applied: the game's own layout subtracts it (font_get_info().spriteIndex). */
		double l = F->prop ? gx : gx + it->tx, t = gy + it->ty;
		quad_tf(it->tex, it->sx, it->sy, it->sw, it->sh, l, t, l + it->tw, t + it->th, x, y, xs, ys, rot, cols);
		return;
	}
	const Glyph *g;
	TexItem *it;
	int yoff = 0;
	if (F->t) {
		const TGlyph *e = tfont_glyph(F->t, ch);
		g = &e->g;
		it = e->page >= 0 ? item_get(F->t->page[e->page].item) : NULL;
		yoff = e->yoff;
	} else {
		FontDef *d = &gd->fonts[F->def];
		g = def_glyph(d, ch);
		it = item_get(d->item);
	}
	if (!g || !it || g->w <= 0 || g->h <= 0)
		return;
	double l = gx + g->offset, t = gy + yoff;
	quad_tf(it->tex, it->sx + g->x - it->tx, it->sy + g->y - it->ty, g->w, g->h,
	        l, t, l + g->w, t + g->h, x, y, xs, ys, rot, cols);
}

/* GameMaker text: halign/valign around (x, y), optional colour gradient
 * (c1 top-left, c2 top-right, c3 bottom-right, c4 bottom-left) */
static void draw_text_full(double x, double y, const char *text, double sep, double maxw,
                           double xs, double ys, double rot, const uint32_t *grad)
{
	RFont *F = font_cur();
	if (!F)
		return;
	tfont_ready(F, text);
	Line *L, one, *heap = NULL;
	int n = 1;
	if (maxw <= 0 && one_line(text)) {
		one = (Line){ text, text + strlen(text) };
		L = &one;
	} else {
		n = layout(F, text, maxw, &heap);
		L = heap;
	}
	double lh = sep > 0 ? sep : font_line_h(F);
	double total_h = n * lh;
	double top = draw_valign == 1 ? -total_h / 2 : draw_valign == 2 ? -total_h : 0;
	top = floor(top);
	for (int i = 0; i < n; i++) {
		double lw = line_width(F, L[i].s, L[i].e);
		double left = draw_halign == 1 ? -floor(lw / 2) : draw_halign == 2 ? -lw : 0;
		double gx = left, gy = top + i * lh;
		const char *p = L[i].s;
		while (p < L[i].e) {
			int ch = utf8_next(&p);
			double adv = glyph_adv(F, ch);
			uint32_t cols[4];
			if (grad && lw > 0) {
				double t0 = (gx - left) / lw, t1 = (gx - left + adv) / lw;
				cols[0] = lerp_col(grad[0], grad[1], t0);
				cols[1] = lerp_col(grad[0], grad[1], t1);
				cols[2] = lerp_col(grad[3], grad[2], t1);
				cols[3] = lerp_col(grad[3], grad[2], t0);
			} else {
				uint32_t c = grad ? grad[0] : rgba(draw_color, draw_alpha);
				cols[0] = cols[1] = cols[2] = cols[3] = c;
			}
			draw_glyph(F, ch, gx, gy, x, y, xs, ys, rot, cols);
			gx += adv;
		}
	}
	free(heap);
}

/* The game's wobbling text (scr_draw_text_arr, native.c): each character drawn by itself with
 * draw_text_color at (x + the widths before it, y + dy), dy alternating between odd and even
 * characters. The same quads, without a script call or a string per letter, and all that
 * share a texture page in one draw. */
void draw_text_wobble(double x, double y, const char *text, double dy_odd, double dy_even, uint32_t color, double alpha)
{
	RFont *F = font_cur();
	uint32_t c = rgba(color, alpha);
	enum { MAXQ = 64 };
	GfxVert v[MAXQ * 6];
	int nv = 0, vtex = -1, j = 0;
	double lh = font_line_h(F);
	tfont_ready(F, text);
	double top = draw_valign == 1 ? floor(-lh / 2) : draw_valign == 2 ? floor(-lh) : 0;
	while (*text) {
		int ch = utf8_next(&text);
		double dy = ++j % 2 ? dy_odd : dy_even;
		if (ch == '\n' || ch == '\r')   /* draws nothing and has no width */
			continue;
		double adv = glyph_adv(F, ch);
		double gx = draw_halign == 1 ? -floor(adv / 2) : draw_halign == 2 ? -adv : 0;
		TexItem *it = NULL;
		double l = 0, t = 0, w = 0, h = 0;
		int sx = 0, sy = 0;
		if (F && F->sprite_font) {
			Sprite *s = spr_get(F->sprite);
			int f = sprite_glyph(F, ch);
			it = s && f >= 0 && f < s->nframes ? item_get(s->frames[f]) : NULL;
			if (it) {
				l = F->prop ? gx : gx + it->tx;
				t = top + it->ty;
				w = it->tw;
				h = it->th;
				sx = it->sx;
				sy = it->sy;
			}
		} else if (F && F->t) {
			const TGlyph *e = tfont_glyph(F->t, ch);
			it = e->page >= 0 ? item_get(F->t->page[e->page].item) : NULL;
			if (it) {
				l = gx + e->g.offset;
				t = top + e->yoff;
				w = e->g.w;
				h = e->g.h;
				sx = e->g.x;
				sy = e->g.y;
			}
		} else if (F) {
			FontDef *d = &gd->fonts[F->def];
			const Glyph *g = def_glyph(d, ch);
			it = g ? item_get(d->item) : NULL;
			if (it) {
				l = gx + g->offset;
				t = top;
				w = g->w;
				h = g->h;
				sx = it->sx + g->x - it->tx;
				sy = it->sy + g->y - it->ty;
			}
		}
		int tex = it && w > 0 && h > 0 ? tex_gfx(it->tex) : 0;
		if (tex && it->tex >= 0) {
			if (nv && (tex != vtex || nv == MAXQ * 6)) {
				gfx_draw(vtex, GFX_TRIANGLES, v, nv);
				nv = 0;
			}
			vtex = tex;
			double sw = F->sprite_font ? it->sw : w, sh = F->sprite_font ? it->sh : h;
			float tw = (float)gtex[it->tex].w, th = (float)gtex[it->tex].h;
			float u0 = sx / tw, v0 = sy / th, u1 = (float)(sx + sw) / tw, v1 = (float)(sy + sh) / th;
			float x0 = (float)(x + l), x1 = (float)(x + (l + w)), y0 = (float)(y + dy + t), y1 = (float)(y + dy + (t + h));
			GfxVert *q = &v[nv];
			q[0] = q[3] = (GfxVert){ x0, y0, u0, v0, c };
			q[1] = (GfxVert){ x1, y0, u1, v0, c };
			q[2] = q[4] = (GfxVert){ x1, y1, u1, v1, c };
			q[5] = (GfxVert){ x0, y1, u0, v1, c };
			nv += 6;
		}
		x += adv;
	}
	if (nv)
		gfx_draw(vtex, GFX_TRIANGLES, v, nv);
}

/* ============================================================= surfaces */

typedef struct {
	bool used;
	int w, h;   /* size the game sees */
	int aw, ah; /* size of the render target behind it (>= w, h) */
	int tex;    /* GameMaker texture id */
	int maker;  /* code entry that created it (-1 runtime), for the free log */
	int id;     /* the id the game holds: gen * MAX_SURF + slot */
	int gen;    /* bumped on each free, so a freed id never names a later surface */
} Surface;

#define MAX_SURF 512
static Surface surfs[MAX_SURF];

/* Surface ids are not reused (as in GameMaker): the TV frees its timer-bar surface every
 * frame outside escapes if surface_exists(bar_surface), with the id of the last escape's
 * surface. With reused ids that freed whatever surface had the id since, e.g. a secret
 * tile's, which then made a new GPU target every frame (~13 ms each on the Vita). */
static Surface *surf_get(int64_t id)
{
	if (id < 0)
		return NULL;
	Surface *s = &surfs[id % MAX_SURF];
	return s->used && s->id == id ? s : NULL;
}

static void surf_alloc(int id, int w, int h)
{
	if (w < 1) w = 1;
	if (h < 1) h = 1;
	if (w > 8192) w = 8192;
	if (h > 8192) h = 8192;
	Surface *s = &surfs[id % MAX_SURF];
	s->used = true;
	s->id = id;
	s->w = s->aw = w;
	s->h = s->ah = h;
	{
		/* rare (a few per room), and each one costs GPU memory on the Vita: log it */
		int c = vm_current_code();
		fprintf(stderr, "[surface] %d: %dx%d target (frame %llu, %s)\n", id, w, h,
		        gvm ? (unsigned long long)gvm->frame : 0ull, c >= 0 ? gd->code[c].name : "runtime");
		s->maker = c;
	}
	int g = gfx_target_create(w, h);
	if (s->tex > 0 && s->tex < ngtex) {
		gtex[s->tex].gfx = g;
		gtex[s->tex].w = w;
		gtex[s->tex].h = h;
	} else {
		s->tex = gtex_new(w, h, g);
	}
}

static void surf_release(Surface *s)
{
	if (s->tex > 0 && s->tex < ngtex && gtex[s->tex].gfx) {
		gfx_tex_free(gtex[s->tex].gfx);
		gtex[s->tex].gfx = 0;
	}
	s->used = false;
	if (++s->gen >= (1 << 21))   /* ids stay well inside an int */
		s->gen = 1;
}

/* render target stack */
typedef struct { int surf; Proj proj; } TargetEnt;
static TargetEnt tstack[32];
static int tsp;
static int base_target = -1;       /* target of the current draw phase */
static Proj base_proj;

static void bind_target(int surf)
{
	cur_target_surf = surf;
	Surface *s = surf_get(surf);
	if (s)
		gfx_set_target(gtex[s->tex].gfx, s->w, s->h);
	else
		gfx_set_target(0, g_win_w, g_win_h);
}

int g_app_surface = 0;
static bool app_surface_auto = true;

/* ============================================================== shaders */

typedef struct { int handle; bool tried; } ShaderRt;
static ShaderRt *shaders_rt;

static int shader_handle(int sh)
{
	if (sh < 0 || sh >= gd->nshaders)
		return 0;
	ShaderRt *s = &shaders_rt[sh];
	if (!s->tried) {
		s->tried = true;
		ShaderDef *d = &gd->shaders[sh];
		char log[2048];
#ifdef PT_VITA
		/* vitaGL translates the GLSL ES variants */
		const char *vs = d->es_vs, *fs = d->es_fs;
		const bool pal_rewrite = true;
#else
		const char *vs = d->vs, *fs = d->fs;
		/* PT_PAL_REWRITE=1 uses the Vita's palette shader on the PC too, to compare */
		const bool pal_rewrite = getenv("PT_PAL_REWRITE") != NULL;
#endif
		/* shd_pal_swapper searches the palette rows for the pixel's colour in a loop whose
		 * exit differs from pixel to pixel, with texture reads inside it (after a possible
		 * discard). That crashed the console's GPU once a level drew many sprites with it.
		 * On the Vita its main() is replaced by an equivalent one in which every pixel
		 * runs the same iterations (the row count comes from uniforms only) and every
		 * texture read is unconditional; the first matching row is picked arithmetically.
		 * Same result: first row within 0.004, swapped to column palette_index, pattern
		 * applied when that row is one of color_array. Up to 64 palette rows. */
		static const char pal_marker[] = "for(float i = palette_UVs.y; i < palette_UVs.w; i += texel_size.y)";
		static const char pal_main[] =
			"void main()\n"
			"{\n"
			"\tvec4 source = texture2D(gm_BaseTexture, v_vTexcoord);\n"
			"\tDoAlphaTest(source);\n"
			"\tfloat pt_rows = texel_size.y > 0.0 ? floor((palette_UVs.w - palette_UVs.y) / texel_size.y + 0.99) : 0.0;\n"
			"\tfloat pt_hit = -1.0;\n"
			"\tfor (int pt_k = 0; pt_k < 64; pt_k++) {\n"
			"\t\tif (float(pt_k) >= pt_rows) break;\n"
			"\t\tvec4 pt_c = texture2D(palette_texture, vec2(palette_UVs.x, palette_UVs.y + float(pt_k) * texel_size.y));\n"
			"\t\tfloat pt_m = step(distance(source, pt_c), 0.004) * step(pt_hit, -0.5);\n"
			"\t\tpt_hit = mix(pt_hit, float(pt_k), pt_m);\n"
			"\t}\n"
			"\tfloat pt_row = max(pt_hit, 0.0);\n"
			"\tfloat i = palette_UVs.y + pt_row * texel_size.y;\n"
			"\tvec4 pt_new = texture2D(palette_texture, vec2(palette_UVs.x + texel_size.x * palette_index, i));\n"
			"\tif (pattern_enabled == 1) {\n"
			"\t\tvec2 pos = (v_vTexcoord - sprite_UVs.xy) * sprite_tex_data.zw;\n"
			"\t\tvec2 edge = (pattern_UVs.zw - pattern_UVs.xy) * pattern_tex_data.zw;\n"
			"\t\tpos = mod(pos + sprite_tex_data.xy, edge + pattern_tex_data.xy);\n"
			"\t\tpos = pos / pattern_tex_data.zw;\n"
			"\t\tvec2 texcoord;\n"
			"\t\ttexcoord.x = sprite_scale.x >= 0.0 ? pattern_UVs.x + pos.x : pattern_UVs.z - pos.x;\n"
			"\t\ttexcoord.y = sprite_scale.y >= 0.0 ? pattern_UVs.y + pos.y : pattern_UVs.w - pos.y;\n"
			"\t\tif (pattern_solid_color == 1)\n"
			"\t\t\ttexcoord = pattern_UVs.xy;\n"
			"\t\tvec4 pat = texture2D(pattern_texture, texcoord);\n"
			"\t\tfloat pt_p = (color_array[0] == pt_row || color_array[1] == pt_row) ? 1.0 : 0.0;\n"
			"\t\tpt_new = mix(pt_new, vec4(mix(pat.rgb, pt_new.rgb, pt_new.a), pat.a), pt_p);\n"
			"\t}\n"
			"\tsource = mix(source, pt_new, step(-0.5, pt_hit));\n"
			"\tgl_FragColor = source * v_vColour;\n"
			"}\n";
		/* shd_outline (the text of Japanese, Russian and other languages with their own fonts):
		 * the original walks two rings of neighbours with sin/cos and a break inside nested
		 * loops; Vita3K stops on that. Same nine neighbours here as fixed offsets, last ones
		 * first, so the neighbour that wins is the one the original found first. */
		static const char outline_main[] =
			"float pt_near(vec2 o, float was)\n"
			"{\n"
			"\tvec2 p = v_vTexcoord + o * size;\n"
			"\tfloat a = v_vColour.a * texture2D(gm_BaseTexture, p).a;\n"
			"\tvec2 in_b = step(uvs.xy, p) * step(p, uvs.zw);\n"
			"\ta *= in_b.x * in_b.y;\n"
			"\treturn a > 0.0 ? a : was;\n"
			"}\n"
			"void main()\n"
			"{\n"
			"\tvec4 col = v_vColour * texture2D(gm_BaseTexture, v_vTexcoord);\n"
			"\tfloat pt_a = 0.0;\n"
			"\tpt_a = pt_near(vec2(0.000000, 1.000000), pt_a);\n"
			"\tpt_a = pt_near(vec2(-1.000000, 0.000000), pt_a);\n"
			"\tpt_a = pt_near(vec2(0.000000, -1.000000), pt_a);\n"
			"\tpt_a = pt_near(vec2(1.000000, 0.000000), pt_a);\n"
			"\tpt_a = pt_near(vec2(0.309017, -0.048943), pt_a);\n"
			"\tpt_a = pt_near(vec2(-0.809017, -0.412215), pt_a);\n"
			"\tpt_a = pt_near(vec2(-0.809017, -1.587785), pt_a);\n"
			"\tpt_a = pt_near(vec2(0.309017, -1.951057), pt_a);\n"
			"\tpt_a = pt_near(vec2(1.000000, -1.000000), pt_a);\n"
			"\tgl_FragColor = (col.a <= 0.0 && pt_a > 0.0) ? vec4(oColor, pt_a) : vec4(col.rgb * col.a, col.a);\n"
			"}\n";
		char *patched = NULL;
		const bool pal_shader = fs && strstr(fs, pal_marker);
		const char *main_at = pal_rewrite && fs && strstr(fs, pal_marker) ? strstr(fs, "void main()") : NULL;
		if (main_at) {
			size_t pre = (size_t)(main_at - fs);
			patched = malloc(pre + sizeof(pal_main));
			memcpy(patched, fs, pre);
			memcpy(patched + pre, pal_main, sizeof(pal_main));
			fs = patched;
			fprintf(stderr, "[draw] %s: palette search rewritten for the Vita GPU\n", d->name);
		}
		main_at = fs && !patched && !strcmp(d->name, "shd_outline") && strstr(fs, "rad_circle") ? strstr(fs, "void main()") : NULL;
		if (main_at) {
			size_t pre = (size_t)(main_at - fs);
			patched = malloc(pre + sizeof(outline_main));
			memcpy(patched, fs, pre);
			memcpy(patched + pre, outline_main, sizeof(outline_main));
			fs = patched;
		}
		log[0] = 0;
#ifdef PT_VITA
		/* the runtime compiler is slow on the Vita; log each compile so a stall is visible */
		fprintf(stderr, "[draw] compiling shader %s\n", d->name);
		fflush(stderr);
		uint64_t t0 = plat_time_us();
		/* debug: shaders named in ux0:data/PizzaTower/noshader.txt (or "*" for all) are
		 * skipped and draw with the default shader. The Vita3K test script uses it for
		 * shd_pal_swapper, whose per-pixel palette loop Vita3K's shader translator cannot
		 * handle (it stalls and eats host RAM); the console runs it fine. */
		{
			static char *skip;
			static bool skip_read;
			if (!skip_read) {
				skip_read = true;
				FILE *f = fopen("ux0:data/PizzaTower/noshader.txt", "rb");
				if (f) {
					skip = calloc(1, 4097);
					fread(skip, 1, 4096, f);
					fclose(f);
				}
			}
			if (skip && (strchr(skip, '*') || strstr(skip, d->name))) {
				fprintf(stderr, "[draw] debug: shader %s skipped\n", d->name);
				vs = fs = NULL;
			}
		}
#endif
		if (vs && fs)
			s->handle = gfx_shader_create(vs, fs, log, sizeof(log));
		if (s->handle && pal_shader)
			gfx_shader_set_cacheable(s->handle);
#ifdef PT_VITA
		fprintf(stderr, "[draw] shader %s: %s (handle %d) in %.0f ms\n", d->name, s->handle ? "ok" : "FAILED",
		        s->handle, (plat_time_us() - t0) / 1000.0);
		fflush(stderr);
#endif
		if (!s->handle && g_render_enabled)
			fprintf(stderr, "[draw] shader %s failed to compile: %s\n", d->name, log);
		free(patched);
	}
	return s->handle;
}

/* ============================================================== cameras */

typedef struct {
	bool used;
	double x, y, w, h, angle;
	double bx, by, sx, sy;
	int target;
} Camera;

#define MAX_CAM 64
static Camera cams[MAX_CAM];

static Camera *cam_get(int64_t id)
{
	return (id >= 0 && id < MAX_CAM && cams[id].used) ? &cams[id] : NULL;
}

/* the room area view `view` shows, for the outside-view events (instance.c) */
bool view_rect(int view, double *x, double *y, double *w, double *h)
{
	if (!g_view_enabled || view < 0 || view >= 8 || !g_view_visible[view])
		return false;
	Camera *C = cam_get(g_view_camera[view]);
	if (!C)
		return false;
	*x = C->x;
	*y = C->y;
	*w = C->w;
	*h = C->h;
	return true;
}

static int cam_create(void)
{
	for (int i = 0; i < MAX_CAM; i++) {
		if (!cams[i].used) {
			cams[i] = (Camera){ true, 0, 0, 960, 540, 0, 0, 0, -1, -1, -1 };
			return i;
		}
	}
	return -1;
}

typedef struct { int x, y, w, h; int surface; } Port;
static Port ports[8];
static int gui_w, gui_h;            /* 0 = follow the window */
static double gui_xs = 1, gui_ys = 1, gui_xo, gui_yo;
static bool gui_max;

/* called by load_room: room views become the cameras view_camera[0..7] */
void draw_room_start(VM *vm, Room *r)
{
	for (int i = 0; i < 8; i++) {
		if (g_view_camera[i] >= 0 && g_view_camera[i] < MAX_CAM)
			cams[g_view_camera[i]].used = false;
		g_view_camera[i] = -1;
	}
	g_view_enabled = (r->flags & 1) != 0;
	for (int i = 0; i < 8; i++) {
		RoomView *v = &r->views[i];
		g_view_visible[i] = v->enabled;
		int c = cam_create();
		if (c < 0)
			continue;
		Camera *C = &cams[c];
		C->x = v->vx; C->y = v->vy;
		C->w = v->vw > 0 ? v->vw : 960; C->h = v->vh > 0 ? v->vh : 540;
		C->bx = v->bx; C->by = v->by;
		C->sx = v->sx; C->sy = v->sy;
		C->target = v->follow;
		g_view_camera[i] = c;
		ports[i] = (Port){ v->px, v->py, v->pw, v->ph, -1 };
	}
	(void)vm;
}

/* ============================================================== layers */

static int32_t next_element_id = 1 << 24;

void draw_layer_loaded(RtLayer *L)
{
	for (int i = 0; i < L->nsprites; i++)
		L->sprites[i].id = next_element_id++;
	for (int i = 0; i < L->nltiles; i++)
		if (L->ltiles[i].id <= 0)
			L->ltiles[i].id = next_element_id++;
}

static void draw_bg_layer(RtLayer *L)
{
	if (!L->bg_visible)
		return;
	Sprite *s = spr_get(L->bg_sprite);
	if (!s) {
		/* a background layer without a sprite fills the view with its colour */
		if (L->bg_alpha > 0) {
			uint32_t c = rgba(L->bg_blend, L->bg_alpha), cols[4] = { c, c, c, c };
			rect_cols(fmin(cur_proj.l, cur_proj.r), fmin(cur_proj.t, cur_proj.b),
			          fmax(cur_proj.l, cur_proj.r), fmax(cur_proj.t, cur_proj.b), cols, false);
		}
		return;
	}
	double xs = 1, ys = 1;
	if (L->bg_stretch) {
		xs = s->width ? (double)gvm->room_width / s->width : 1;
		ys = s->height ? (double)gvm->room_height / s->height : 1;
	}
	double x = L->x, y = L->y;
	if (L->bg_htiled || L->bg_vtiled)
		draw_sprite_tiled_(L->bg_sprite, L->bg_index, x + s->origin_x * xs, y + s->origin_y * ys, xs, ys,
		                   L->bg_blend, L->bg_alpha, L->bg_htiled, L->bg_vtiled);
	else
		draw_sprite_ext_(L->bg_sprite, L->bg_index, x + s->origin_x * xs, y + s->origin_y * ys, xs, ys, 0,
		                 L->bg_blend, L->bg_alpha);
}

static void draw_tile_layer(RtLayer *L)
{
	if (!L->tiles || L->tileset < 0 || L->tileset >= gd->ntilesets)
		return;
	Tileset *ts = &gd->tilesets[L->tileset];
	TexItem *it = item_get(ts->item);
	if (!it)
		return;
	int tw = ts->tile_w, th = ts->tile_h;
	if (tw <= 0 || th <= 0)
		return;
	double vl = fmin(cur_proj.l, cur_proj.r), vr = fmax(cur_proj.l, cur_proj.r);
	double vt = fmin(cur_proj.t, cur_proj.b), vb = fmax(cur_proj.t, cur_proj.b);
	int c0 = (int)floor((vl - L->x) / tw) - 1, c1 = (int)ceil((vr - L->x) / tw) + 1;
	int r0 = (int)floor((vt - L->y) / th) - 1, r1 = (int)ceil((vb - L->y) / th) + 1;
	if (c0 < 0) c0 = 0;
	if (r0 < 0) r0 = 0;
	if (c1 > L->tiles_w) c1 = L->tiles_w;
	if (r1 > L->tiles_h) r1 = L->tiles_h;
	uint32_t c = rgba(0xffffff, 1), cols[4] = { c, c, c, c };
	int frame = 0;
	if (ts->frames > 1 && ts->frame_time > 0)
		frame = (int)((gvm->frame * 1000000 / (gvm->room_speed > 0 ? gvm->room_speed : 60)) / ts->frame_time) % ts->frames;
	/* Unrotated tiles are written here straight into a vertex buffer, with the values
	 * quad_tf gives them (angle 0: x + l * xs, y + t * ys, uv = texel / page size), and
	 * handed over in chunks: ~560 quad_tf calls a frame in ruin_11 were most of the
	 * console's ~1.4 ms in layers. Rotated tiles still go through quad_tf, in order. */
	int tex = tex_gfx(it->tex);
	if (it->tex >= 0 && !tex)
		return;
	float pw = it->tex >= 0 ? (float)gtex[it->tex].w : 1, ph = it->tex >= 0 ? (float)gtex[it->tex].h : 1;
	enum { TCHUNK = 128 };
	static GfxVert tv[TCHUNK * 6];   /* 15 KB: off the stack */
	int ntv = 0;
	for (int r = r0; r < r1; r++) {
		for (int cc = c0; cc < c1; cc++) {
			uint32_t t = L->tiles[r * L->tiles_w + cc];
			int idx = (int)(t & 0x7ffff);
			if (idx == 0 || t == 0xffffffffu)
				continue;
			if (ts->frames > 1 && idx < ts->count)
				idx = (int)ts->ids[idx * ts->frames + frame];
			int col = idx % ts->columns, row = idx / ts->columns;
			int sx = it->sx - it->tx + col * (tw + 2 * ts->border_x) + ts->border_x;
			int sy = it->sy - it->ty + row * (th + 2 * ts->border_y) + ts->border_y;
			bool mirror = (t >> 28) & 1, flip = (t >> 29) & 1, rot = (t >> 30) & 1;
			double x = L->x + cc * tw, y = L->y + r * th;
			if (!rot) {
				double xs = mirror ? -1 : 1, ys = flip ? -1 : 1;
				double bx = x + (mirror ? tw : 0), by = y + (flip ? th : 0);
				float x0 = (float)(bx + 0 * xs), x1 = (float)(bx + tw * xs);
				float y0 = (float)(by + 0 * ys), y1 = (float)(by + th * ys);
				float u0 = sx / pw, v0 = sy / ph, u1 = (sx + tw) / pw, v1 = (sy + th) / ph;
				GfxVert *q = tv + ntv * 6;
				q[0] = (GfxVert){ x0, y0, u0, v0, c };
				q[1] = (GfxVert){ x1, y0, u1, v0, c };
				q[2] = (GfxVert){ x1, y1, u1, v1, c };
				q[3] = q[0];
				q[4] = q[2];
				q[5] = (GfxVert){ x0, y1, u0, v1, c };
				if (++ntv == TCHUNK) {
					gfx_draw(tex, GFX_TRIANGLES, tv, ntv * 6);
					ntv = 0;
				}
			} else {
				if (ntv) {
					gfx_draw(tex, GFX_TRIANGLES, tv, ntv * 6);
					ntv = 0;
				}
				/* rotated 90 degrees clockwise, then mirrored/flipped */
				double xs = mirror ? -1 : 1, ys = flip ? -1 : 1;
				quad_tf(it->tex, sx, sy, tw, th, -tw / 2.0, -th / 2.0, tw / 2.0, th / 2.0,
				        x + tw / 2.0, y + th / 2.0, xs, ys, -90, cols);
			}
		}
	}
	if (ntv)
		gfx_draw(tex, GFX_TRIANGLES, tv, ntv * 6);
}

/* the layer's own position moves everything on it (the PC program adds it too, 0x1400ab900):
 * obj_parrallax scrolls the Assets_BG/FG decorations this way */
static void draw_asset_layer(RtLayer *L)
{
	for (int i = 0; i < L->nltiles; i++) {
		LayerTile *t = &L->ltiles[i];
		if (!t->visible)
			continue;
		uint32_t c = rgba(t->blend, t->alpha), cols[4] = { c, c, c, c };
		draw_sprite_part_(t->sprite, 0, t->left, t->top, t->w, t->h, L->x + t->x, L->y + t->y, t->sx, t->sy, cols);
	}
	for (int i = 0; i < L->nsprites; i++) {
		LayerSprite *s = &L->sprites[i];
		if (!s->visible)
			continue;
		draw_sprite_ext_(s->sprite, s->index, L->x + s->x, L->y + s->y, s->sx, s->sy, s->angle, s->blend, s->alpha);
	}
}

/* per-step layer motion and animation. Runs before the frame's first event, as in the PC program
 * (0x14013d4a7): obj_parrallax then sets the position of the layers it handles, and reuses their
 * speeds as swing size (the beach balloons' 10 moved them 10 px down when this ran after it) */
void draw_layers_step(VM *vm)
{
	for (int i = 0; i < vm->nlayers; i++) {
		RtLayer *L = &vm->layers[i];
		if (L->deleted)
			continue;
		L->x += L->hspeed;
		L->y += L->vspeed;
		if (L->type == 1) {
			Sprite *s = spr_get(L->bg_sprite);
			if (s && s->nframes > 1) {
				/* the layer's speed is in its own unit (not a multiple of the sprite's speed:
				 * Oh Shit's bg_sewerwall, 20 fps, ran at 20 * 20 / 60 frames per step) */
				double sp = L->bg_speed;
				if (L->bg_speed_type == 0)
					sp = sp / (vm->room_speed > 0 ? vm->room_speed : 60);
				L->bg_index = fmod(L->bg_index + sp, s->nframes);
			}
		}
		for (int k = 0; k < L->nsprites; k++) {
			LayerSprite *e = &L->sprites[k];
			Sprite *s = spr_get(e->sprite);
			if (s && s->nframes > 1) {
				/* the element's speed scales the sprite's own playback speed, like an instance's
				 * image_speed (its speed type field is 0 in every room checked, so it cannot be
				 * frames per second: John Gutter's torches, spr_lamp at 20 fps, ran at 1) */
				double sp = e->speed * (s->speed_type == 0 ? s->speed / (vm->room_speed > 0 ? vm->room_speed : 60) : s->speed);
				e->index = fmod(e->index + sp, s->nframes);
			}
		}
	}
}

/* ============================================================== frame */

typedef struct {
	double depth;
	int order;
	RtLayer *layer;     /* non-instance layer, or NULL */
	Instance *inst;
	int psys;           /* particle system, or -1 */
} DrawItem;

static int cmp_item(const void *a, const void *b)
{
	const DrawItem *x = a, *y = b;
	if (x->depth != y->depth)
		return x->depth < y->depth ? 1 : -1;
	return x->order < y->order ? -1 : x->order > y->order;
}

static DrawItem *items;
static int cap_items;

/* merge sort by cmp_item's order (deepest first, then order), inline: this runs for
 * each draw event every frame, and qsort's calls through the comparator showed up */
static inline bool item_before(const DrawItem *x, const DrawItem *y)
{
	return x->depth != y->depth ? x->depth > y->depth : x->order < y->order;
}

static void sort_items(DrawItem *a, int n)
{
	static DrawItem *tmp;
	static int cap;
	for (int i = 1; i < n; i++)   /* often sorted already: then no work */
		if (item_before(&a[i], &a[i - 1]))
			goto unsorted;
	return;
unsorted:
	if (n > cap) {
		cap = n * 2;
		tmp = realloc(tmp, cap * sizeof *tmp);
	}
	/* runs of 8 by insertion, then bottom-up merges between a and tmp */
	for (int s = 0; s < n; s += 8) {
		int e = s + 8 < n ? s + 8 : n;
		for (int i = s + 1; i < e; i++) {
			DrawItem v = a[i];
			int j = i - 1;
			while (j >= s && item_before(&v, &a[j])) {
				a[j + 1] = a[j];
				j--;
			}
			a[j + 1] = v;
		}
	}
	DrawItem *src = a, *dst = tmp;
	for (int w = 8; w < n; w *= 2) {
		for (int s = 0; s < n; s += 2 * w) {
			int m = s + w < n ? s + w : n, e = s + 2 * w < n ? s + 2 * w : n;
			int i = s, j = m, k = s;
			while (i < m && j < e)
				dst[k++] = item_before(&src[j], &src[i]) ? src[j++] : src[i++];
			while (i < m)
				dst[k++] = src[i++];
			while (j < e)
				dst[k++] = src[j++];
		}
		DrawItem *t = src;
		src = dst;
		dst = t;
	}
	if (src != a)
		memcpy(a, src, n * sizeof *a);
}

static bool inst_layer_visible(VM *vm, Instance *in)
{
	if (in->layer < 0)
		return true;
	RtLayer *L = layer_find(vm, in->layer);
	return !L || L->visible;
}

/* the draw list for event sub: Draw (0) takes every visible instance (they get the default
 * draw); the other draw events only instances whose object has that event, since running
 * the event on the others does nothing. Relative order is the same either way. */
static int build_list(VM *vm, int sub, bool with_layers)
{
	int n = 0;
	int need = vm->ninstances + vm->nlayers + 1;
	if (need > cap_items) {
		cap_items = need * 2;
		items = realloc(items, cap_items * sizeof(DrawItem));
	}
	if (with_layers) {
		for (int i = 0; i < vm->nlayers; i++) {
			RtLayer *L = &vm->layers[i];
			if (L->deleted || !L->visible || L->type == 2)
				continue;
			items[n] = (DrawItem){ L->depth, n, L, NULL, -1 };
			n++;
		}
	}
	/* the other draw events: only the instances whose object has the event (same order) */
	GMObject *const *view = NULL;
	int nview = sub != 0 ? event_view(vm, EV_DRAW, sub, &view) : -1;
	Instance *next_in = vm->instances;
	for (int vi = 0;; vi++) {
		Instance *in;
		if (nview >= 0) {
			if (vi >= nview)
				break;
			in = (Instance *)view[vi];
		} else {
			if (!(in = next_in))
				break;
			next_in = in->next_all;
		}
		if (in->destroyed || !in->active || !in->visible)
			continue;
		if (nview < 0 && sub != 0 && !object_has_event(vm, in->object_index, EV_DRAW, sub))
			continue;
		if (!inst_layer_visible(vm, in))
			continue;
		if (n >= cap_items) {
			cap_items *= 2;
			items = realloc(items, cap_items * sizeof(DrawItem));
		}
		/* equal depth: the newest instance is drawn first (underneath), as in GameMaker */
		items[n] = (DrawItem){ in->depth, 1000000000 - n, NULL, in, -1 };
		n++;
	}
	if (with_layers) {
		double pd[64];
		int pid[64];
		int np = particles_systems(pd, pid, 64);
		if (n + np > cap_items) {
			cap_items = (n + np) * 2;
			items = realloc(items, cap_items * sizeof(DrawItem));
		}
		for (int k = 0; k < np; k++, n++)
			items[n] = (DrawItem){ pd[k], 1500000000 + n, NULL, NULL, pid[k] };
	}
	sort_items(items, n);
	return n;
}

static void default_draw(Instance *in)
{
	if (in->sprite_index >= 0)
		draw_sprite_ext_(in->sprite_index, in->image_index, in->x, in->y, in->image_xscale, in->image_yscale,
		                 in->image_angle, in->image_blend, in->image_alpha);
}

/* a layer's own script (layer_script_begin / _end), in the draw event like the PC program */
static void run_layer_script(VM *vm, int code)
{
	if (code < 0)
		return;
	int et = vm->event_type, en = vm->event_number;
	vm->event_type = EV_DRAW;
	vm->event_number = 0;
	rv_release(vm_run_code(vm, code, vm->global, vm->global, 0, NULL));
	vm->event_type = et;
	vm->event_number = en;
}

static void run_draw_event(VM *vm, int sub, bool with_layers)
{
	if (sub != 0 && !event_anyone(vm, EV_DRAW, sub))   /* (no list walk for an event nobody has) */
		return;
	prof_zone_begin(PZ_DRAWLIST);
	int n = build_list(vm, sub, with_layers);
	/* the list can be rebuilt by nested draws; copy it */
	DrawItem *list = malloc((n ? n : 1) * sizeof(DrawItem));
	memcpy(list, items, n * sizeof(DrawItem));
	prof_zone_end(PZ_DRAWLIST);
	for (int i = 0; i < n; i++) {
		if (list[i].psys >= 0) {
			particles_draw(list[i].psys);
			continue;
		}
		if (list[i].layer) {
			RtLayer *L = list[i].layer;
			prof_zone_begin(PZ_LAYERS);
			int z = L->type == 1 ? PZ_L_BG : L->type == 4 ? PZ_L_TILE : PZ_L_ASSET;
			int after = L->script_end;
			run_layer_script(vm, L->script_begin);
			prof_zone_begin(z);
			if (L->type == 1) draw_bg_layer(L);
			else if (L->type == 4) draw_tile_layer(L);
			else if (L->type == 3) draw_asset_layer(L);
			prof_zone_end(z);
			run_layer_script(vm, after);
			prof_zone_end(PZ_LAYERS);
			continue;
		}
		Instance *in = list[i].inst;
		if (in->destroyed)
			continue;
		GMObject *oo = vm->other;
		vm->other = (GMObject *)in;
		bool ran = event_perform(vm, in, in->object_index, EV_DRAW, sub);
		vm->other = oo;
		if (!ran && sub == 0)
			default_draw(in);
	}
	free(list);
}

static void reset_frame_state(void)
{
	tsp = 0;
	gfx_shader_use(0);
	cur_shader = -1;
}

static void phase_target(int surf, float l, float t, float r, float b)
{
	reset_frame_state();
	base_target = surf;
	bind_target(surf);
	set_proj(l, t, r, b);
	base_proj = cur_proj;
}

static void gui_proj(void)
{
	int gw = gui_w > 0 ? gui_w : g_win_w, gh = gui_h > 0 ? gui_h : g_win_h;
	if (gui_max)
		set_proj((float)(-gui_xo / gui_xs), (float)(-gui_yo / gui_ys),
		         (float)((g_win_w - gui_xo) / gui_xs), (float)((g_win_h - gui_yo) / gui_ys));
	else if (gw == g_win_w && gh < g_win_h && g_win_h - gh <= 8) {
		/* a 960x540 interface on the Vita's 960x544 screen: drawn 1:1 in the middle, like the
		 * game picture. Stretched, four rows come out twice (seen in the pause menu, which
		 * draws the game picture into the interface) */
		int off = (g_win_h - gh) / 2;
		set_proj(0, (float)-off, (float)gw, (float)(g_win_h - off));
	}
	else
		set_proj(0, 0, (float)gw, (float)gh);
	base_proj = cur_proj;
}

void render_frame(VM *vm)
{
	gvm = vm;
	Surface *app = surf_get(g_app_surface);
	if (!app)
		surf_alloc(g_app_surface, g_win_w, g_win_h);
	app = surf_get(g_app_surface);

	/* Pre Draw */
	phase_target(-1, 0, 0, (float)g_win_w, (float)g_win_h);
	g_gfx_drop_screen = g_bench_mode == 2;
	gfx_clear(0, 1);
	run_draw_event(vm, 76, false);
	g_gfx_drop_screen = false;

	/* views into the application surface */
	Room *room = (vm->room >= 0 && vm->room < gd->nrooms) ? &gd->rooms[vm->room] : NULL;
	phase_target(g_app_surface, 0, 0, (float)app->w, (float)app->h);
	gfx_clear(room && room->draw_bg_color ? room->bg_color : 0, 1);
	int drawn = 0;
	if (g_view_enabled) {
		for (int v = 0; v < 8; v++) {
			if (!g_view_visible[v])
				continue;
			Camera *C = cam_get(g_view_camera[v]);
			if (!C)
				continue;
			phase_target(g_app_surface, (float)C->x, (float)C->y, (float)(C->x + C->w), (float)(C->y + C->h));
			run_draw_event(vm, 72, false);
			run_draw_event(vm, 0, true);
			run_draw_event(vm, 73, false);
			drawn++;
		}
	}
	if (!drawn) {
		phase_target(g_app_surface, 0, 0, (float)app->w, (float)app->h);
		run_draw_event(vm, 72, false);
		run_draw_event(vm, 0, true);
		run_draw_event(vm, 73, false);
	}

	/* application surface to the window, kept to its aspect */
	phase_target(-1, 0, 0, (float)g_win_w, (float)g_win_h);
	app = surf_get(g_app_surface);
	if (app_surface_auto && app) {
		double k = fmin((double)g_win_w / app->w, (double)g_win_h / app->h);
		double w = app->w * k, h = app->h * k;
		uint32_t c = 0xffffffffu, cols[4] = { c, c, c, c };
		gfx_set_blend(false, 0, 0, 0, 0);
		quad_tf(app->tex, 0, 0, app->w, app->h, 0, 0, app->w, app->h,
		        (g_win_w - w) / 2, (g_win_h - h) / 2, k, k, 0, cols);
		gfx_set_blend(true, BF_SRC_ALPHA, BF_INV_SRC_ALPHA, BF_SRC_ALPHA, BF_INV_SRC_ALPHA);
	}

	/* Post Draw */
	run_draw_event(vm, 77, false);

	/* GUI */
	phase_target(-1, 0, 0, (float)g_win_w, (float)g_win_h);
	gui_proj();
	run_draw_event(vm, 74, false);
	run_draw_event(vm, 64, false);
	run_draw_event(vm, 75, false);
	gfx_frame_done();
	reset_frame_state();
	tex_frame++;
	pf_frame();
}

static bool mt_init(int k);

void draw_init(VM *vm)
{
	gvm = vm;
	gd = vm->data;
	textures_init();
	pf_init();
	fonts_init();
	shaders_rt = calloc(gd->nshaders ? gd->nshaders : 1, sizeof(ShaderRt));
	surf_alloc(g_app_surface, g_win_w, g_win_h);
#ifdef PT_VITA
	/* every shader now, at boot, so none is compiled mid-level; after the first boot they
	 * come from the card's shader cache (gfx_gl.c) */
	extern unsigned g_shader_cache_hits, g_shader_cache_stores;
	uint64_t t0 = plat_time_us();
	int ok = 0;
	for (int i = 0; i < gd->nshaders; i++)
		ok += shader_handle(i) != 0;
	mt_init(0), mt_init(1);
	fprintf(stderr, "[draw] %d of %d shaders ready in %.0f ms (%u from the cache, %u added to it)\n", ok,
	        gd->nshaders, (plat_time_us() - t0) / 1000.0, g_shader_cache_hits, g_shader_cache_stores);
#endif
}

int draw_pages_loaded(void) { return pages_loaded; }
size_t draw_page_bytes(void) { return page_bytes; }

/* window size GameMaker starts with: the first room's first view port */
void draw_initial_size(GameData *g, int *w, int *h)
{
	*w = g->win_w > 0 ? g->win_w : 960;
	*h = g->win_h > 0 ? g->win_h : 540;
	if (g->nroom_order <= 0)
		return;
	Room *r = &g->rooms[g->room_order[0]];
	if ((r->flags & 1) && r->views[0].enabled && r->views[0].pw > 0) {
		*w = r->views[0].pw;
		*h = r->views[0].ph;
	} else if (!(r->flags & 1)) {
		*w = r->width;
		*h = r->height;
	}
}

/* ============================================================ built-ins */

static Instance *self_inst(VM *vm)
{
	return (vm->self && vm->self->type == OBJ_INSTANCE) ? (Instance *)vm->self : NULL;
}

/* -------------------------------------------------------------- state */

BI(draw_set_alpha) { UNUSED; draw_alpha = R(0); *ret = rv_undef(); }
BI(draw_get_alpha) { UNUSED; *ret = rv_real(draw_alpha); }
BI(draw_set_color) { UNUSED; draw_color = (uint32_t)I(0) & 0xffffff; *ret = rv_undef(); }
BI(draw_get_color) { UNUSED; *ret = rv_real(draw_color); }
BI(draw_set_font) { UNUSED; draw_font = (int)I(0); *ret = rv_undef(); }
BI(draw_get_font) { UNUSED; *ret = rv_real(draw_font); }
BI(draw_set_halign) { UNUSED; draw_halign = (int)I(0); *ret = rv_undef(); }
BI(draw_get_halign) { UNUSED; *ret = rv_real(draw_halign); }
BI(draw_set_valign) { UNUSED; draw_valign = (int)I(0); *ret = rv_undef(); }
BI(draw_get_valign) { UNUSED; *ret = rv_real(draw_valign); }

static bool blend_on = true;
static int blend_src = BF_SRC_ALPHA, blend_dst = BF_INV_SRC_ALPHA;

static void apply_blend(void)
{
	gfx_set_blend(blend_on, blend_src, blend_dst, blend_src, blend_dst);
}

BI(gpu_set_blendmode)
{
	UNUSED;
	switch (I(0)) {
	case 1: blend_src = BF_SRC_ALPHA; blend_dst = BF_ONE; break;            /* bm_add */
	case 2: blend_src = BF_SRC_ALPHA; blend_dst = BF_INV_SRC_COLOR; break;  /* bm_max */
	case 3: blend_src = BF_ZERO; blend_dst = BF_INV_SRC_COLOR; break;       /* bm_subtract */
	default: blend_src = BF_SRC_ALPHA; blend_dst = BF_INV_SRC_ALPHA; break; /* bm_normal */
	}
	apply_blend();
	*ret = rv_undef();
}
BI(gpu_set_blendmode_ext)
{
	UNUSED;
	if (argc == 1 && args[0].kind == VT_ARRAY) {
		blend_src = (int)rv_to_int(arr_get(args[0].a, 0));
		blend_dst = (int)rv_to_int(arr_get(args[0].a, 1));
	} else {
		blend_src = (int)I(0);
		blend_dst = (int)I(1);
	}
	apply_blend();
	*ret = rv_undef();
}
BI(gpu_set_blendenable) { UNUSED; blend_on = B(0); apply_blend(); *ret = rv_undef(); }
BI(gpu_set_texfilter) { UNUSED; tex_filter = B(0); gfx_set_filter(tex_filter); *ret = rv_undef(); }
/* only the base texture's sampler changes the sprite filtering; Pizza Tower turns
 * filtering on for its palette sampler (looked up at texel centres anyway), and
 * filtering the sprite itself would break the exact colour matching of its
 * palette-swap shader */
BI(gpu_set_texfilter_ext)
{
	UNUSED;
	if (I(0) == gfx_base_sampler()) {
		tex_filter = B(1);
		gfx_set_filter(tex_filter);
	}
	*ret = rv_undef();
}
static bool cmask[4] = { true, true, true, true };
BI(gpu_set_colorwriteenable)
{
	UNUSED;
	for (int i = 0; i < 4; i++)
		cmask[i] = argc == 1 && args[0].kind == VT_ARRAY ? rv_to_bool(arr_get(args[0].a, i)) : B(i);
	gfx_set_colormask(cmask[0], cmask[1], cmask[2], cmask[3]);
	*ret = rv_undef();
}
static bool atest;
static double atest_ref;
BI(gpu_set_alphatestenable) { UNUSED; atest = B(0); gfx_set_alphatest(atest, (float)(atest_ref / 255)); *ret = rv_undef(); }
BI(gpu_set_alphatestref) { UNUSED; atest_ref = R(0); gfx_set_alphatest(atest, (float)(atest_ref / 255)); *ret = rv_undef(); }

/* ------------------------------------------------------------ sprites */

BI(draw_sprite)
{
	UNUSED;
	Instance *s = self_inst(vm);
	double sub = R(1);
	if (sub == -1 && s)
		sub = s->image_index;
	draw_sprite_ext_((int)I(0), sub, R(2), R(3), 1, 1, 0, 0xffffff, draw_alpha);
	*ret = rv_undef();
}

BI(draw_sprite_ext)
{
	UNUSED;
	Instance *s = self_inst(vm);
	double sub = R(1);
	if (sub == -1 && s)
		sub = s->image_index;
	draw_sprite_ext_((int)I(0), sub, R(2), R(3), R(4), R(5), R(6), (uint32_t)I(7), R(8));
	*ret = rv_undef();
}

BI(draw_self)
{
	UNUSED;
	Instance *s = self_inst(vm);
	if (s)
		default_draw(s);
	*ret = rv_undef();
}

BI(draw_sprite_part)
{
	UNUSED;
	Instance *s = self_inst(vm);
	double sub = R(1);
	if (sub == -1 && s)
		sub = s->image_index;
	uint32_t c = rgba(0xffffff, draw_alpha), cols[4] = { c, c, c, c };
	draw_sprite_part_((int)I(0), sub, R(2), R(3), R(4), R(5), R(6), R(7), 1, 1, cols);
	*ret = rv_undef();
}

BI(draw_sprite_part_ext)
{
	UNUSED;
	Instance *s = self_inst(vm);
	double sub = R(1);
	if (sub == -1 && s)
		sub = s->image_index;
	uint32_t c = rgba((uint32_t)I(10), R(11)), cols[4] = { c, c, c, c };
	draw_sprite_part_((int)I(0), sub, R(2), R(3), R(4), R(5), R(6), R(7), R(8), R(9), cols);
	*ret = rv_undef();
}

BI(draw_sprite_stretched_ext)
{
	UNUSED;
	Sprite *sp = spr_get(I(0));
	if (sp && sp->width > 0 && sp->height > 0) {
		Instance *s = self_inst(vm);
		double sub = R(1);
		if (sub == -1 && s)
			sub = s->image_index;
		double xs = R(4) / sp->width, ys = R(5) / sp->height;
		draw_sprite_ext_((int)I(0), sub, R(2) + sp->origin_x * xs, R(3) + sp->origin_y * ys, xs, ys, 0,
		                 (uint32_t)I(6), R(7));
	}
	*ret = rv_undef();
}

BI(draw_sprite_stretched)
{
	UNUSED;
	Sprite *sp = spr_get(I(0));
	if (sp && sp->width > 0 && sp->height > 0) {
		double xs = R(4) / sp->width, ys = R(5) / sp->height;
		draw_sprite_ext_((int)I(0), R(1), R(2) + sp->origin_x * xs, R(3) + sp->origin_y * ys, xs, ys, 0,
		                 0xffffff, draw_alpha);
	}
	*ret = rv_undef();
}

/* The PC runner ignores a tiled sprite's origin: (x, y) is a tile's top left corner (its tiling
 * routine only uses the origin when neither axis tiles; the public HTML5 runner differs). The
 * boss doors' faces are centred in the door because of it. */
static void gml_sprite_tiled(int spr, double sub, double x, double y, double xs, double ys, uint32_t col, double alpha)
{
	Sprite *s = spr_get(spr);
	if (s)
		draw_sprite_tiled_(spr, sub, x + s->origin_x * xs, y + s->origin_y * ys, xs, ys, col, alpha, true, true);
}

BI(draw_sprite_tiled)
{
	UNUSED;
	gml_sprite_tiled((int)I(0), R(1), R(2), R(3), 1, 1, 0xffffff, draw_alpha);
	*ret = rv_undef();
}

BI(draw_sprite_tiled_ext)
{
	UNUSED;
	gml_sprite_tiled((int)I(0), R(1), R(2), R(3), R(4), R(5), (uint32_t)I(6), R(7));
	*ret = rv_undef();
}

BI(sprite_get_texture)
{
	UNUSED;
	Sprite *s = spr_get(I(0));
	TexItem *it = s ? item_get(frame_of(s, R(1))) : NULL;
	*ret = rv_real(it ? it->tex : -1);
}

BI(sprite_get_uvs)
{
	UNUSED;
	Sprite *s = spr_get(I(0));
	TexItem *it = s ? item_get(frame_of(s, R(1))) : NULL;
	GMArray *a = arr_new(8);
	if (it && it->tex >= 0 && it->tex < ngtex) {
		double w = gtex[it->tex].w, h = gtex[it->tex].h;
		arr_set(a, 0, rv_real(it->sx / w));
		arr_set(a, 1, rv_real(it->sy / h));
		arr_set(a, 2, rv_real((it->sx + it->sw) / w));
		arr_set(a, 3, rv_real((it->sy + it->sh) / h));
		arr_set(a, 4, rv_real(it->tx));
		arr_set(a, 5, rv_real(it->ty));
		arr_set(a, 6, rv_real(it->bw ? (double)it->tw / it->bw : 1));
		arr_set(a, 7, rv_real(it->bh ? (double)it->th / it->bh : 1));
	} else {
		for (int i = 0; i < 8; i++)
			arr_set(a, i, rv_real(i == 2 || i == 3 || i >= 6 ? 1 : 0));
	}
	*ret = rv_array(a);
}

/* ---- tiles cut to a sprite's shape, in one pass
 * Pizza Granny's box and the pictures behind the tower's gates are a tiled sprite seen
 * through the shape of another one. The game puts them together on two surfaces: every one
 * of them on screen takes the GPU off the game's picture (or the HUD) and back, and fills
 * the box four times over; making the surfaces cost 45-100 ms on the console each time a
 * box opened. Here the shape is drawn straight to the target with a shader that takes the
 * colour from the tiles. The result is the same as long as the shape's alpha is 0 or 255
 * and the bottom layer of tiles is opaque, which holds for the game's sprites. */
static struct { bool tried; int sh, u_org, u_size, u_src, u_trim, u_off, u_tiles; } MT[2];   /* [1]: trimmed tiles */

static bool mt_init(int k)
{
	if (MT[k].tried)
		return MT[k].sh > 0;
	MT[k].tried = true;
#ifdef PT_VITA
#define MT_VER ""
#define MT_FP "precision highp float;\n"
#else
#define MT_VER "#version 120\n"
#define MT_FP ""
#endif
	static const char vs[] =
		MT_VER
		"attribute vec3 in_Position;\n"
		"attribute vec4 in_Colour;\n"
		"attribute vec2 in_TextureCoord;\n"
		"uniform mat4 gm_Matrices[5];\n"
		"uniform vec2 u_org;\n"
		"varying vec2 v_vTexcoord;\n"
		"varying vec4 v_vColour;\n"
		"varying vec2 v_pos;\n"
		"void main() {\n"
		"  gl_Position = gm_Matrices[4] * vec4(in_Position, 1.0);\n"
		"  v_vColour = in_Colour;\n"
		"  v_vTexcoord = in_TextureCoord;\n"
		"  v_pos = in_Position.xy - u_org;\n"
		"}\n";
#define MT_FS(trim_u, trim) \
		MT_VER MT_FP \
		"uniform sampler2D gm_BaseTexture;\n" \
		"uniform sampler2D u_tiles;\n" \
		"uniform vec4 u_size;\n"   /* tile size, 1 / tile size */ \
		"uniform vec4 u_src;\n"    /* the tile on its page, page units per pixel */ \
		"uniform vec2 u_off;\n" \
		trim_u \
		"varying vec2 v_vTexcoord;\n" \
		"varying vec4 v_vColour;\n" \
		"varying vec2 v_pos;\n" \
		"void main() {\n" \
		"  float a = texture2D(gm_BaseTexture, v_vTexcoord).a;\n" \
		"  vec2 t = fract((floor(v_pos) + 0.5 - u_off) * u_size.zw) * u_size.xy;\n" \
		trim \
		"  vec4 c = texture2D(u_tiles, u_src.xy + t * u_src.zw);\n" \
		"  a = a * c.a;\n" \
		"  gl_FragColor = vec4(c.rgb * mix(1.0, a, v_vColour.r), a);\n"   /* red 1: premultiplied */ \
		"}\n"
	static const char fs_plain[] = MT_FS("", "");
	static const char fs_trim[] = MT_FS("uniform vec4 u_trim;\n",
		"  t = t - u_trim.xy;\n"
		"  vec2 q = step(vec2(0.0, 0.0), t) * step(t, u_trim.zw);\n"
		"  a = a * q.x * q.y;\n");
	char log[1024];
	int h = gfx_shader_create(vs, k ? fs_trim : fs_plain, log, sizeof log);
	if (h <= 0) {
		fprintf(stderr, "[draw] tile shader %d: %s\n", k, log);
		return false;
	}
	MT[k].u_org = gfx_shader_uniform(h, "u_org");
	MT[k].u_size = gfx_shader_uniform(h, "u_size");
	MT[k].u_src = gfx_shader_uniform(h, "u_src");
	MT[k].u_off = gfx_shader_uniform(h, "u_off");
	MT[k].u_tiles = gfx_shader_uniform(h, "u_tiles");
	MT[k].u_trim = k ? gfx_shader_uniform(h, "u_trim") : -1;
	if (MT[k].u_org < 0 || MT[k].u_size < 0 || MT[k].u_src < 0 || MT[k].u_off < 0 || MT[k].u_tiles < 0 || (k && MT[k].u_trim < 0)) {
		fprintf(stderr, "[draw] tile shader %d: a uniform is missing\n", k);
		return false;
	}
	MT[k].sh = h;
	return true;
}

/* can tiles be drawn this way now? gui: in the HUD's state (shd_alphafix, colours already
 * multiplied by alpha), else in the room's (no shader, normal blending) */
bool draw_masked_ready(bool gui)
{
	if (!blend_on || atest || tex_filter || draw_alpha != 1 || !cmask[0] || !cmask[1] || !cmask[2] || !cmask[3])
		return false;
	if (gui ? !(cur_shader >= 0 && strcmp(gd->shaders[cur_shader].name, "shd_alphafix") == 0 && blend_src == BF_ONE &&
	            blend_dst == BF_INV_SRC_ALPHA)
	        : !(cur_shader < 0 && blend_src == BF_SRC_ALPHA && blend_dst == BF_INV_SRC_ALPHA))
		return false;
	return mt_init(0) && mt_init(1);
}

/* does this box touch what the current projection shows? */
bool draw_box_visible(double x, double y, double w, double h)
{
	double l = fmin(cur_proj.l, cur_proj.r), r = fmax(cur_proj.l, cur_proj.r);
	double t = fmin(cur_proj.t, cur_proj.b), b = fmax(cur_proj.t, cur_proj.b);
	return x + w > l - 1 && x < r + 1 && y + h > t - 1 && y < b + 1;
}

/* the size of the surface the game would use for a shape scaled like this; false if the
 * shape would not fill it exactly */
bool draw_masked_fits(int shape, double xs, double ys)
{
	Sprite *s = spr_get(shape);
	if (!s || s->origin_x != 0 || s->origin_y != 0 || xs <= 0 || ys <= 0)
		return false;
	double w = s->width * xs, h = s->height * ys;
	return w - floor(w) < 0.01 && h - floor(h) < 0.01;
}

/* tiles of sprite `tiles`, a tile's corner at (tx, ty) from the box's corner, inside frame
 * sub of sprite `shape`, whose box has its corner at (x, y). gui: snapped to whole pixels,
 * as the surface's copy was (its pixels are looked up at the HUD's pixel centres) */
void draw_masked_tiles(bool gui, int shape, double sub, double x, double y, double xs, double ys, int tiles, double tsub,
                       double tx, double ty)
{
	Sprite *m = spr_get(shape), *t = spr_get(tiles);
	TexItem *it = t ? item_get(frame_of(t, tsub)) : NULL;
	if (!m || !it || it->tw <= 0 || it->th <= 0 || t->width <= 0 || t->height <= 0)
		return;
	int tex = tex_gfx(it->tex);
	if (!tex)
		return;
	if (gui)
		x = ceil(x - 0.5), y = ceil(y - 0.5);
	double W = t->width, H = t->height, pw = gtex[it->tex].w, ph = gtex[it->tex].h;
	double kx = (double)it->sw / it->tw, ky = (double)it->sh / it->th;
	bool trim = it->tx != 0 || it->ty != 0 || it->tw != t->width || it->th != t->height;
	/* whole pixels, halves the way the surface's rasterization went (the pattern moves half a
	 * pixel a frame) */
	double ox = floor(tx + 0.5), oy = floor(ty + 0.5);
	ox -= floor(ox / W) * W;
	oy -= floor(oy / H) * H;
	int k = trim;
	gfx_shader_use(MT[k].sh);
	gfx_set_sampler(MT[k].u_tiles, tex);
	gfx_uniform_f(MT[k].u_org, 2, (float[]){ (float)x, (float)y });
	gfx_uniform_f(MT[k].u_size, 4, (float[]){ (float)W, (float)H, (float)(1 / W), (float)(1 / H) });
	gfx_uniform_f(MT[k].u_src, 4, (float[]){ (float)(it->sx / pw), (float)(it->sy / ph), (float)(kx / pw), (float)(ky / ph) });
	gfx_uniform_f(MT[k].u_off, 2, (float[]){ (float)ox, (float)oy });
	if (trim)
		gfx_uniform_f(MT[k].u_trim, 4, (float[]){ (float)it->tx, (float)it->ty, (float)it->tw, (float)it->th });
	draw_sprite_ext_(shape, sub, x + m->origin_x, y + m->origin_y, xs, ys, 0, gui ? 0xffffff : 0, 1);
	gfx_shader_use(cur_shader >= 0 ? shader_handle(cur_shader) : 0);
}

/* sprite_create_from_surface(surf, x, y, w, h, removeback, smooth, xorig, yorig) */
BI(sprite_create_from_surface)
{
	UNUSED;
	Surface *s = surf_get(I(0));
	*ret = rv_real(-1);
	if (!s)
		return;
	int x = (int)I(1), y = (int)I(2), w = (int)I(3), h = (int)I(4);
	if (w <= 0 || h <= 0 || w > 8192 || h > 8192)
		return;
	/* copied on the GPU, into a texture of its own: reading it back first (as this used to)
	 * waits for the GPU to finish everything queued, 102 ms on the Vita when the pause menu
	 * takes its picture of the game */
	int g = gfx_target_create(w, h);
	if (!g)
		return;
	gfx_set_target(g, w, h);
	gfx_set_projection(0, 0, (float)w, (float)h);
	gfx_shader_use(0);
	gfx_set_blend(false, 0, 0, 0, 0);
	gfx_set_alphatest(false, 0);
	gfx_set_colormask(true, true, true, true);
	gfx_set_filter(false);
	uint32_t c = 0xffffffffu, cols[4] = { c, c, c, c };
	quad_tf(s->tex, x, y, w, h, 0, 0, w, h, 0, 0, 1, 1, 0, cols);
	bind_target(cur_target_surf);   /* everything back as it was */
	set_proj(cur_proj.l, cur_proj.t, cur_proj.r, cur_proj.b);
	gfx_shader_use(cur_shader >= 0 ? shader_handle(cur_shader) : 0);
	apply_blend();
	gfx_set_alphatest(atest, (float)(atest_ref / 255));
	gfx_set_colormask(cmask[0], cmask[1], cmask[2], cmask[3]);
	gfx_set_filter(tex_filter);
	int tex = gtex_new(w, h, g);
	int it = item_new();
	gd->items[it] = (TexItem){ 0, 0, w, h, 0, 0, w, h, w, h, tex };
	gd->sprites = realloc(gd->sprites, (gd->nsprites + 1) * sizeof(Sprite));
	Sprite *sp = &gd->sprites[gd->nsprites];
	memset(sp, 0, sizeof(*sp));
	sp->name = "__surface_sprite";
	sp->width = w;
	sp->height = h;
	sp->origin_x = (int)I(7);
	sp->origin_y = (int)I(8);
	sp->bbox_right = w - 1;
	sp->bbox_bottom = h - 1;
	sp->nframes = 1;
	sp->speed = 1;
	sp->speed_type = 1;
	sp->frames = malloc(sizeof(int));
	sp->frames[0] = it;
	*ret = rv_real(gd->nsprites++);
}

/* sprite_add(file, frames, removeback, smooth, xorig, yorig): one frame (all the game asks for,
 * besides the strips of a fan translation's picture fonts, which are not supported) */
BI(sprite_add)
{
	UNUSED;
	char path[1024];
	int w, h, frames = (int)I(1);
	long len = 0;
	size_t bytes = 0;
	*ret = rv_real(-1);
	path_for_read(S(0), path, sizeof path);
	uint64_t t0 = plat_time_us();
	FILE *f = frames <= 1 ? fopen(path, "rb") : NULL;
	uint8_t *d = NULL;
	if (f) {
		fseek(f, 0, SEEK_END);
		len = ftell(f);
		fseek(f, 0, SEEK_SET);
		d = len > 0 ? malloc(len) : NULL;
		if (d && fread(d, 1, len, f) != (size_t)len)
			len = 0;
		fclose(f);
	}
	BigPic *big = d && png_size(d, len, &w, &h) ? big_load(d, len, w, h, &bytes) : NULL;
	free(d);
	if (!big) {
		fprintf(stderr, "[sprite_add] %s: %s\n", S(0), frames > 1 ? "more than one frame" : "cannot be loaded");
		return;
	}
	fprintf(stderr, "[sprite_add] %s: %dx%d, %u KB as tiles, %.0f ms\n", S(0), w, h, (unsigned)(bytes / 1024),
	        (plat_time_us() - t0) / 1000.0);
	int tex = gtex_new(w, h, 0), it = item_new();
	gtex[tex].big = big;
	gd->items[it] = (TexItem){ 0, 0, w, h, 0, 0, w, h, w, h, tex };
	gd->sprites = realloc(gd->sprites, (gd->nsprites + 1) * sizeof(Sprite));
	Sprite *sp = &gd->sprites[gd->nsprites];
	memset(sp, 0, sizeof(*sp));
	sp->name = "__file_sprite";
	sp->width = w;
	sp->height = h;
	sp->origin_x = (int)I(4);
	sp->origin_y = (int)I(5);
	sp->bbox_right = w - 1;
	sp->bbox_bottom = h - 1;
	sp->nframes = 1;
	sp->speed = 1;
	sp->speed_type = 1;
	sp->frames = malloc(sizeof(int));
	sp->frames[0] = it;
	*ret = rv_real(gd->nsprites++);
}

BI(sprite_delete)
{
	UNUSED;
	Sprite *s = spr_get(I(0));
	if (s && strcmp(s->name, "__surface_sprite") == 0 && s->nframes > 0) {
		TexItem *it = item_get(s->frames[0]);
		if (it && it->tex >= gd->npages && it->tex < ngtex && gtex[it->tex].gfx) {
			gfx_tex_free(gtex[it->tex].gfx);
			gtex[it->tex].gfx = 0;
		}
		s->nframes = 0;
	} else if (s && strcmp(s->name, "__file_sprite") == 0 && s->nframes > 0) {
		TexItem *it = item_get(s->frames[0]);
		if (it && big_of(it)) {
			big_free(gtex[it->tex].big);
			gtex[it->tex].big = NULL;
		}
		s->nframes = 0;
	}
	*ret = rv_bool(s != NULL);
}

/* -------------------------------------------------------------- text */

BI(draw_text)
{
	UNUSED;
	GMString *s = rv_to_string(argc > 2 ? args[2] : rv_undef());
	draw_text_full(R(0), R(1), s->text, -1, -1, 1, 1, 0, NULL);
	rv_release(rv_strobj(s));
	*ret = rv_undef();
}

BI(draw_text_ext)
{
	UNUSED;
	GMString *s = rv_to_string(argc > 2 ? args[2] : rv_undef());
	draw_text_full(R(0), R(1), s->text, R(3), R(4), 1, 1, 0, NULL);
	rv_release(rv_strobj(s));
	*ret = rv_undef();
}

BI(draw_text_transformed)
{
	UNUSED;
	GMString *s = rv_to_string(argc > 2 ? args[2] : rv_undef());
	draw_text_full(R(0), R(1), s->text, -1, -1, R(3), R(4), R(5), NULL);
	rv_release(rv_strobj(s));
	*ret = rv_undef();
}

BI(draw_text_ext_transformed)
{
	UNUSED;
	GMString *s = rv_to_string(argc > 2 ? args[2] : rv_undef());
	draw_text_full(R(0), R(1), s->text, R(3), R(4), R(5), R(6), R(7), NULL);
	rv_release(rv_strobj(s));
	*ret = rv_undef();
}

/* draw_text_colour(x, y, string, c1, c2, c3, c4, alpha) */
BI(draw_text_colour)
{
	UNUSED;
	GMString *s = rv_to_string(argc > 2 ? args[2] : rv_undef());
	double a = R(7);
	uint32_t g[4] = { rgba((uint32_t)I(3), a), rgba((uint32_t)I(4), a), rgba((uint32_t)I(5), a), rgba((uint32_t)I(6), a) };
	draw_text_full(R(0), R(1), s->text, -1, -1, 1, 1, 0, g);
	rv_release(rv_strobj(s));
	*ret = rv_undef();
}

static double text_arg_size(RValue v, bool height, double sep, double w)
{
	GMString *s = rv_to_string(v);
	double tw, th;
	text_size(s->text, sep, w, &tw, &th);
	rv_release(rv_strobj(s));
	return height ? th : tw;
}

BI(string_width) { UNUSED; *ret = rv_real(text_arg_size(argc ? args[0] : rv_undef(), false, -1, -1)); }
BI(string_height) { UNUSED; *ret = rv_real(text_arg_size(argc ? args[0] : rv_undef(), true, -1, -1)); }
BI(string_width_ext) { UNUSED; *ret = rv_real(text_arg_size(argc ? args[0] : rv_undef(), false, R(1), R(2))); }
BI(string_height_ext) { UNUSED; *ret = rv_real(text_arg_size(argc ? args[0] : rv_undef(), true, R(1), R(2))); }

static void sprite_font_big(RFont *F)
{
	Sprite *s = spr_get(F->sprite);
	F->big = 0;
	if (!s)
		return;
	for (int f = 0; f < s->nframes; f++) {
		TexItem *it = item_get(s->frames[f]);
		int w = F->prop ? (it ? it->tw : 0) : s->width;
		if (w > F->big)
			F->big = w;
	}
}

/* font_get_info(font): the fields the game reads */
BI(font_get_info)
{
	UNUSED;
	int64_t f = I(0);
	*ret = rv_undef();
	if (f < 0 || f >= nfonts || !fonts[f].used)
		return;
	RFont *F = &fonts[f];
	GMObject *o = struct_new();
	VM *v = vm;
	#define SETF(key, val) vm_map_set(&o->vars, name_id(v->data, key, true), val)
	SETF("spriteIndex", rv_real(F->sprite_font ? F->sprite : -1));
	SETF("size", rv_real(F->sprite_font ? font_line_h(F) : F->t ? F->t->size : fabs(gd->fonts[F->def].size)));
	SETF("name", rv_str(F->sprite_font ? "" : F->t ? F->t->path : gd->fonts[F->def].name));
	SETF("bold", rv_bool(false));
	SETF("italic", rv_bool(false));
	SETF("sdfEnabled", rv_bool(false));
	SETF("ascender", rv_real(F->sprite_font ? 0 : F->t ? F->t->ascent : gd->fonts[F->def].ascender));
	SETF("ascenderOffset", rv_real(F->sprite_font || F->t ? 0 : gd->fonts[F->def].ascender_offset));
	#undef SETF
	*ret = rv_obj(o);
	obj_release(o);
}

/* font_add_sprite_ext(sprite, string_map, prop, sep) */
BI(font_add_sprite_ext)
{
	UNUSED;
	int f = font_new();
	RFont *F = &fonts[f];
	memset(F, 0, sizeof(*F));
	F->used = true;
	F->sprite_font = true;
	F->sprite = (int)I(0);
	F->prop = B(2);
	F->sep = (int)I(3);
	const char *p = S(1);
	int cap = (int)strlen(p) + 1;
	F->map = malloc(cap * sizeof(CharMap));
	int frame = 0;
	while (*p)
		F->map[F->nmap++] = (CharMap){ utf8_next(&p), frame++ };
	qsort(F->map, F->nmap, sizeof(CharMap), cmp_charmap);
	Sprite *s = spr_get(F->sprite);
	F->line_h = s ? s->height : 16;
	sprite_font_big(F);
	*ret = rv_real(f);
}

BI(font_add_sprite)
{
	UNUSED;
	/* consecutive characters starting at `first` */
	int f = font_new();
	RFont *F = &fonts[f];
	memset(F, 0, sizeof(*F));
	F->used = true;
	F->sprite_font = true;
	F->sprite = (int)I(0);
	F->prop = B(2);
	F->sep = (int)I(3);
	Sprite *s = spr_get(F->sprite);
	int n = s ? s->nframes : 0;
	F->map = malloc((n ? n : 1) * sizeof(CharMap));
	for (int i = 0; i < n; i++)
		F->map[F->nmap++] = (CharMap){ (int)I(1) + i, i };
	F->line_h = s ? s->height : 16;
	sprite_font_big(F);
	*ret = rv_real(f);
}

BI(font_add_enable_aa) { UNUSED; font_aa = B(0); *ret = rv_undef(); }

extern char g_lang_file[256];   /* builtins_core.c: the language file read last */

/* the outlines of every character the language's text has are read now, while the game shows
 * its loading picture, rather than one by one when they first appear */
static void ttf_prefetch(Ttf *t)
{
	char path[1024];
	if (!g_lang_file[0])
		return;
	path_for_read(g_lang_file, path, sizeof path);
	FILE *f = fopen(path, "rb");
	if (!f)
		return;
	fseek(f, 0, SEEK_END);
	long len = ftell(f);
	fseek(f, 0, SEEK_SET);
	char *d = len > 0 ? malloc(len + 4) : NULL;
	uint8_t *seen = calloc(1, 0x10000 / 8);
	int *chars = malloc(0x10000 * sizeof *chars / 4), n = 0;
	if (d && seen && chars) {
		len = (long)fread(d, 1, len, f);
		d[len] = 0;
		const char *p = d;
		while (*p && n < 0x10000 / 4) {
			int c = utf8_next(&p);
			if (c > 32 && c < 0x10000 && !(seen[c >> 3] >> (c & 7) & 1)) {
				seen[c >> 3] |= (uint8_t)(1 << (c & 7));
				chars[n++] = c;
			}
		}
		ttf_want(t, chars, n);
	}
	fclose(f);
	free(d);
	free(seen);
	free(chars);
}

/* font_add(file, size, bold, italic, first, last): GameMaker makes the characters of a .ttf as
 * they are needed, also those outside first..last */
BI(font_add)
{
	UNUSED;
	*ret = rv_real(-1);
	char path[1024];
	path_for_read(S(0), path, sizeof path);
	uint64_t t0 = plat_time_us();
	Ttf *ttf = NULL;
	for (int i = 0; i < nfonts && !ttf; i++)
		if (fonts[i].used && fonts[i].t && strcmp(fonts[i].t->path, S(0)) == 0)
			ttf = fonts[i].t->ttf;
	bool fresh = !ttf;
	if (fresh && (ttf = ttf_open(path)) != NULL)
		ttf_prefetch(ttf);
	TFont *t = ttf ? calloc(1, sizeof *t) : NULL;
	if (!t) {
		fprintf(stderr, "[font_add] %s: cannot be loaded\n", S(0));
		return;
	}
	int upm, asc, desc, gap;
	ttf_metrics(ttf, &upm, &asc, &desc, &gap);
	t->ttf = ttf;
	snprintf(t->path, sizeof t->path, "%s", S(0));
	t->size = R(1);
	t->scale = (float)(t->size * 96 / 72 / upm);
	t->ascent = (int)ceil(asc * t->scale);
	t->aa = font_aa;
	t->cap = 256;
	t->tab = malloc(t->cap * sizeof *t->tab);
	for (int i = 0; i < t->cap; i++)
		t->tab[i].ch = -1;
	int f = font_new();
	RFont *F = &fonts[f];
	memset(F, 0, sizeof *F);
	F->used = true;
	F->t = t;
	F->line_h = t->ascent + (int)ceil(-desc * t->scale);
	fprintf(stderr, "[font_add] %s, %g points%s: line height %d, %.0f ms\n", S(0), t->size, t->aa ? "" : " (no smoothing)",
	        F->line_h, (plat_time_us() - t0) / 1000.0);
	*ret = rv_real(f);
}

BI(font_delete)
{
	UNUSED;
	int64_t f = I(0);
	if (f >= gd->nfonts && f < nfonts && fonts[f].used) {
		free(fonts[f].map);
		fonts[f].map = NULL;
		if (fonts[f].t)
			tfont_free(fonts[f].t);
		fonts[f].t = NULL;
		fonts[f].used = false;
	}
	*ret = rv_undef();
}

BI(font_exists) { UNUSED; int64_t f = I(0); *ret = rv_bool(f >= 0 && f < nfonts && fonts[f].used); }

/* ------------------------------------------------------------- shapes */

BI(draw_rectangle)
{
	UNUSED;
	uint32_t c = rgba(draw_color, draw_alpha), cols[4] = { c, c, c, c };
	rect_cols(R(0), R(1), R(2), R(3), cols, B(4));
	*ret = rv_undef();
}

BI(draw_rectangle_colour)
{
	UNUSED;
	uint32_t cols[4] = { rgba((uint32_t)I(4), draw_alpha), rgba((uint32_t)I(5), draw_alpha),
	                     rgba((uint32_t)I(6), draw_alpha), rgba((uint32_t)I(7), draw_alpha) };
	rect_cols(R(0), R(1), R(2), R(3), cols, B(8));
	*ret = rv_undef();
}

BI(draw_line)
{
	UNUSED;
	uint32_t c = rgba(draw_color, draw_alpha);
	line_w(R(0), R(1), R(2), R(3), 1, c, c);
	*ret = rv_undef();
}

BI(draw_line_width)
{
	UNUSED;
	uint32_t c = rgba(draw_color, draw_alpha);
	line_w(R(0), R(1), R(2), R(3), R(4), c, c);
	*ret = rv_undef();
}

BI(draw_line_colour)
{
	UNUSED;
	line_w(R(0), R(1), R(2), R(3), 1, rgba((uint32_t)I(4), draw_alpha), rgba((uint32_t)I(5), draw_alpha));
	*ret = rv_undef();
}

static void circle(double x, double y, double r, uint32_t c1, uint32_t c2, bool outline)
{
	const int seg = 24;
	for (int i = 0; i < seg; i++) {
		double a0 = i * 2 * M_PI / seg, a1 = (i + 1) * 2 * M_PI / seg;
		double x0 = x + cos(a0) * r, y0 = y + sin(a0) * r, x1 = x + cos(a1) * r, y1 = y + sin(a1) * r;
		if (outline)
			line_w(x0, y0, x1, y1, 1, c2, c2);
		else
			fill_tri(x, y, x0, y0, x1, y1, c1, c2, c2);
	}
}

BI(draw_circle)
{
	UNUSED;
	uint32_t c = rgba(draw_color, draw_alpha);
	circle(R(0), R(1), R(2), c, c, B(3));
	*ret = rv_undef();
}

BI(draw_circle_colour)
{
	UNUSED;
	circle(R(0), R(1), R(2), rgba((uint32_t)I(3), draw_alpha), rgba((uint32_t)I(4), draw_alpha), B(5));
	*ret = rv_undef();
}

BI(draw_triangle)
{
	UNUSED;
	uint32_t c = rgba(draw_color, draw_alpha);
	if (B(6)) {
		line_w(R(0), R(1), R(2), R(3), 1, c, c);
		line_w(R(2), R(3), R(4), R(5), 1, c, c);
		line_w(R(4), R(5), R(0), R(1), 1, c, c);
	} else {
		fill_tri(R(0), R(1), R(2), R(3), R(4), R(5), c, c, c);
	}
	*ret = rv_undef();
}

BI(draw_triangle_colour)
{
	UNUSED;
	uint32_t c1 = rgba((uint32_t)I(6), draw_alpha), c2 = rgba((uint32_t)I(7), draw_alpha), c3 = rgba((uint32_t)I(8), draw_alpha);
	if (B(9)) {
		line_w(R(0), R(1), R(2), R(3), 1, c1, c2);
		line_w(R(2), R(3), R(4), R(5), 1, c2, c3);
		line_w(R(4), R(5), R(0), R(1), 1, c3, c1);
	} else {
		fill_tri(R(0), R(1), R(2), R(3), R(4), R(5), c1, c2, c3);
	}
	*ret = rv_undef();
}

/* draw_healthbar(x1, y1, x2, y2, amount, backcol, mincol, maxcol, direction, showback, showborder) */
BI(draw_healthbar)
{
	UNUSED;
	double x1 = R(0), y1 = R(1), x2 = R(2), y2 = R(3), amt = fmax(0, fmin(100, R(4))) / 100;
	if (B(9)) {
		uint32_t c = rgba((uint32_t)I(5), draw_alpha), cols[4] = { c, c, c, c };
		rect_cols(x1, y1, x2, y2, cols, false);
	}
	uint32_t fc = rgba(lerp_col((uint32_t)I(6), (uint32_t)I(7), amt), draw_alpha), cols[4] = { fc, fc, fc, fc };
	switch (I(8)) {
	case 1: rect_cols(x2 - (x2 - x1) * amt, y1, x2, y2, cols, false); break;
	case 2: rect_cols(x1, y1, x2, y1 + (y2 - y1) * amt, cols, false); break;
	case 3: rect_cols(x1, y2 - (y2 - y1) * amt, x2, y2, cols, false); break;
	default: rect_cols(x1, y1, x1 + (x2 - x1) * amt, y2, cols, false); break;
	}
	if (B(10)) {
		uint32_t c = rgba(0, draw_alpha), bc[4] = { c, c, c, c };
		rect_cols(x1, y1, x2, y2, bc, true);
	}
	*ret = rv_undef();
}

BI(draw_clear) { UNUSED; gfx_clear((uint32_t)I(0), 1); *ret = rv_undef(); }
BI(draw_clear_alpha)
{
	UNUSED;
	gfx_clear((uint32_t)I(0), (float)R(1));
	Surface *s = cur_target_surf > 0 ? surf_get(cur_target_surf) : NULL;
	cov.valid = s && R(1) <= 0 && s->w <= COV_W * 8 && s->h <= COV_H * 8;
	if (cov.valid) {
		cov.surf = cur_target_surf;
		memset(cov.c, 0, sizeof cov.c);
	}
	*ret = rv_undef();
}

/* ----------------------------------------------------------- surfaces */

BI(surface_create)
{
	UNUSED;
	for (int i = 1; i < MAX_SURF; i++) {
		if (!surfs[i].used) {
			int id = surfs[i].gen * MAX_SURF + i;
			surf_alloc(id, (int)I(0), (int)I(1));
			*ret = rv_real(id);
			return;
		}
	}
	*ret = rv_real(-1);
}

BI(surface_exists) { UNUSED; *ret = rv_bool(surf_get(I(0)) != NULL); }

BI(surface_free)
{
	UNUSED;
	Surface *s = surf_get(I(0));
	if (s && I(0) != g_app_surface) {
		/* a surface freed by other code than made it: log the first few (surface churn) */
		static int nlog;
		int c = vm_current_code();
		if (c != s->maker && nlog < 40) {
			nlog++;
			fprintf(stderr, "[surface] %d freed by %s (made by %s, frame %llu)\n", (int)I(0),
			        c >= 0 ? gd->code[c].name : "runtime", s->maker >= 0 ? gd->code[s->maker].name : "runtime",
			        gvm ? (unsigned long long)gvm->frame : 0ull);
		}
		surf_release(s);
	}
	*ret = rv_undef();
}

BI(surface_get_width) { UNUSED; Surface *s = surf_get(I(0)); *ret = rv_real(s ? s->w : -1); }
BI(surface_get_height) { UNUSED; Surface *s = surf_get(I(0)); *ret = rv_real(s ? s->h : -1); }

BI(surface_resize)
{
	UNUSED;
	int64_t id = I(0);
	Surface *s = surf_get(id);
	int w = (int)I(1), h = (int)I(2);
	if (w < 1) w = 1;
	if (h < 1) h = 1;
	if (s && (s->w != w || s->h != h)) {
		gfx_flush();
		if (w <= s->aw && h <= s->ah) {
			/* Shrinking (or growing back) within the render target only changes the size
			 * the game sees: the TV's timer bar resizes its surface every frame as the
			 * time runs down, and a new GPU target each time used up the Vita's VRAM. */
			s->w = w;
			s->h = h;
		} else {
			int nw = w > s->aw ? w : s->aw, nh = h > s->ah ? h : s->ah;
			if (gtex[s->tex].gfx)
				gfx_tex_free(gtex[s->tex].gfx);
			surf_alloc((int)id, nw, nh);
			s->w = w;
			s->h = h;
		}
		if (cur_target_surf == id)
			bind_target((int)id);
	}
	*ret = rv_bool(s != NULL);
}

BI(surface_set_target)
{
	UNUSED;
	Surface *s = surf_get(I(0));
	if (!s || tsp >= 32) {
		*ret = rv_bool(false);
		return;
	}
	tstack[tsp++] = (TargetEnt){ cur_target_surf, cur_proj };
	bind_target((int)I(0));
	set_proj(0, 0, (float)s->w, (float)s->h);
	*ret = rv_bool(true);
}

BI(surface_reset_target)
{
	UNUSED;
	if (tsp > 0) {
		TargetEnt e = tstack[--tsp];
		bind_target(e.surf);
		set_proj(e.proj.l, e.proj.t, e.proj.r, e.proj.b);
	} else {
		bind_target(base_target);
		set_proj(base_proj.l, base_proj.t, base_proj.r, base_proj.b);
	}
	*ret = rv_bool(true);
}

BI(surface_get_target) { UNUSED; *ret = rv_real(cur_target_surf); }
BI(surface_get_texture) { UNUSED; Surface *s = surf_get(I(0)); *ret = rv_real(s ? s->tex : -1); }

BI(surface_getpixel)
{
	UNUSED;
	Surface *s = surf_get(I(0));
	uint8_t px[4] = { 0, 0, 0, 0 };
	if (s)
		gfx_tex_read(gtex[s->tex].gfx, (int)I(1), (int)I(2), 1, 1, px);
	*ret = rv_real(px[0] | (px[1] << 8) | (px[2] << 16));
}

static void draw_surf(int64_t id, double x, double y, double xs, double ys, double rot, uint32_t col, double a)
{
	Surface *s = surf_get(id);
	if (!s)
		return;
	uint32_t c = rgba(col, a), cols[4] = { c, c, c, c };
	if (cov.valid && cov.surf == id && cur_target_surf != id && rot == 0 && cur_shader >= 0 &&
	    strcmp(gd->shaders[cur_shader].name, "shd_outline") == 0) {
		int nx = (s->w + 7) >> 3, ny = (s->h + 7) >> 3;
		for (int j = 0; j < ny; j++) {
			for (int i = 0; i < nx; i++) {
				if (cov.c[j][i] != 1)
					continue;
				int e = i + 1, k = j + 1;
				while (e < nx && cov.c[j][e] == 1)
					e++;
				/* downwards as long as the same squares are set */
				while (k < ny && !memcmp(&cov.c[k][i], &cov.c[j][i], (size_t)(e - i)))
					k++;
				for (int m = j; m < k; m++)
					memset(&cov.c[m][i], 2, (size_t)(e - i));
				int l = i * 8, t = j * 8, w = e * 8 < s->w ? e * 8 - l : s->w - l, h = k * 8 < s->h ? k * 8 - t : s->h - t;
				quad_tf(s->tex, l, t, w, h, l, t, l + w, t + h, x, y, xs, ys, 0, cols);
				i = e - 1;
			}
		}
		for (int j = 0; j < ny; j++)
			for (int i = 0; i < nx; i++)
				cov.c[j][i] = cov.c[j][i] != 0;
		return;
	}
	quad_tf(s->tex, 0, 0, s->w, s->h, 0, 0, s->w, s->h, x, y, xs, ys, rot, cols);
}

BI(draw_surface) { UNUSED; draw_surf(I(0), R(1), R(2), 1, 1, 0, 0xffffff, draw_alpha); *ret = rv_undef(); }
BI(draw_surface_ext)
{
	UNUSED;
	draw_surf(I(0), R(1), R(2), R(3), R(4), R(5), (uint32_t)I(6), R(7));
	*ret = rv_undef();
}
BI(draw_surface_stretched)
{
	UNUSED;
	Surface *s = surf_get(I(0));
	if (s)
		draw_surf(I(0), R(1), R(2), R(3) / s->w, R(4) / s->h, 0, 0xffffff, draw_alpha);
	*ret = rv_undef();
}
BI(draw_surface_part)
{
	UNUSED;
	Surface *s = surf_get(I(0));
	if (s) {
		uint32_t c = rgba(0xffffff, draw_alpha), cols[4] = { c, c, c, c };
		quad_tf(s->tex, (int)I(1), (int)I(2), (int)I(3), (int)I(4), 0, 0, R(3), R(4), R(5), R(6), 1, 1, 0, cols);
	}
	*ret = rv_undef();
}

BI(application_surface_draw_enable) { UNUSED; app_surface_auto = B(0); *ret = rv_undef(); }

/* ------------------------------------------------------------ shaders */

BI(shader_set)
{
	UNUSED;
	int sh = (int)I(0);
	int h = shader_handle(sh);
	cur_shader = h ? sh : -1;
	gfx_shader_use(h);
	*ret = rv_undef();
}
BI(shader_reset) { UNUSED; cur_shader = -1; gfx_shader_use(0); *ret = rv_undef(); }
BI(shader_current) { UNUSED; *ret = rv_real(cur_shader); }
BI(shader_is_compiled) { UNUSED; *ret = rv_bool(shader_handle((int)I(0)) != 0); }
BI(shader_get_uniform)
{
	UNUSED;
	int loc = gfx_shader_uniform(shader_handle((int)I(0)), S(1));
	if (strcmp(S(1), "sprite_UVs") == 0)
		spr_uvs_loc = loc;
	*ret = rv_real(loc);
}
BI(shader_get_sampler_index) { UNUSED; *ret = rv_real(gfx_shader_uniform(shader_handle((int)I(0)), S(1))); }
BI(shader_set_uniform_f)
{
	UNUSED;
	float v[4] = { 0, 0, 0, 0 };
	int n = argc - 1;
	if (n > 4) n = 4;
	for (int i = 0; i < n; i++)
		v[i] = (float)R(i + 1);
	if (n == 4 && (int)I(0) == spr_uvs_loc)
		memcpy(spr_uvs, v, sizeof spr_uvs);
	if (n > 0)
		gfx_uniform_f((int)I(0), n, v);
	*ret = rv_undef();
}
BI(shader_set_uniform_i)
{
	UNUSED;
	int v[4] = { 0, 0, 0, 0 };
	int n = argc - 1;
	if (n > 4) n = 4;
	for (int i = 0; i < n; i++)
		v[i] = (int)I(i + 1);
	if (n > 0)
		gfx_uniform_i((int)I(0), n, v);
	*ret = rv_undef();
}
BI(shader_set_uniform_f_array)
{
	UNUSED;
	if (argc > 1 && args[1].kind == VT_ARRAY) {
		GMArray *a = args[1].a;
		float *v = malloc((a->len ? a->len : 1) * sizeof(float));
		for (int i = 0; i < a->len; i++)
			v[i] = (float)rv_to_real(a->items[i]);
		gfx_uniform_farray((int)I(0), a->len, v);
		free(v);
	}
	*ret = rv_undef();
}
BI(texture_set_stage) { UNUSED; gfx_set_sampler((int)I(0), tex_gfx((int)I(1))); *ret = rv_undef(); }

BI(texture_get_texel_width)
{
	UNUSED;
	int64_t t = I(0);
	*ret = rv_real(t >= 0 && t < ngtex && gtex[t].w ? 1.0 / gtex[t].w : 0);
}
BI(texture_get_texel_height)
{
	UNUSED;
	int64_t t = I(0);
	*ret = rv_real(t >= 0 && t < ngtex && gtex[t].h ? 1.0 / gtex[t].h : 0);
}
BI(texture_get_width) { UNUSED; *ret = rv_real(1); }
BI(texture_get_height) { UNUSED; *ret = rv_real(1); }
BI(texture_get_uvs)
{
	UNUSED;
	GMArray *a = arr_new(8);
	for (int i = 0; i < 8; i++)
		arr_set(a, i, rv_real(i == 2 || i == 3 || i >= 6 ? 1 : 0));
	*ret = rv_array(a);
}
BI(texture_prefetch) { UNUSED; *ret = rv_undef(); }
BI(texture_flush) { UNUSED; *ret = rv_undef(); }

/* ------------------------------------------------------------ cameras */

BI(camera_create) { UNUSED; *ret = rv_real(cam_create()); }
BI(camera_destroy) { UNUSED; Camera *c = cam_get(I(0)); if (c) c->used = false; *ret = rv_undef(); }
BI(view_get_camera) { UNUSED; int64_t v = I(0); *ret = rv_real(v >= 0 && v < 8 ? g_view_camera[v] : -1); }
BI(view_set_camera) { UNUSED; int64_t v = I(0); if (v >= 0 && v < 8) g_view_camera[v] = (int32_t)I(1); *ret = rv_undef(); }
BI(view_get_visible) { UNUSED; int64_t v = I(0); *ret = rv_bool(v >= 0 && v < 8 && g_view_visible[v]); }
BI(view_set_visible) { UNUSED; int64_t v = I(0); if (v >= 0 && v < 8) g_view_visible[v] = B(1); *ret = rv_undef(); }
#define PORT_GET(name, field) \
	BI(name) { UNUSED; int64_t v = I(0); *ret = rv_real(v >= 0 && v < 8 ? ports[v].field : 0); }
#define PORT_SET(name, field) \
	BI(name) { UNUSED; int64_t v = I(0); if (v >= 0 && v < 8) ports[v].field = (int)I(1); *ret = rv_undef(); }
PORT_GET(view_get_xport, x) PORT_GET(view_get_yport, y) PORT_GET(view_get_wport, w) PORT_GET(view_get_hport, h)
PORT_GET(view_get_surface_id, surface)
PORT_SET(view_set_xport, x) PORT_SET(view_set_yport, y) PORT_SET(view_set_wport, w) PORT_SET(view_set_hport, h)
PORT_SET(view_set_surface_id, surface)

#define CAM_GET(name, expr, dflt) \
	BI(name) { UNUSED; Camera *c = cam_get(I(0)); *ret = rv_real(c ? (expr) : (dflt)); }
CAM_GET(camera_get_view_x, c->x, 0) CAM_GET(camera_get_view_y, c->y, 0)
CAM_GET(camera_get_view_width, c->w, 0) CAM_GET(camera_get_view_height, c->h, 0)
CAM_GET(camera_get_view_angle, c->angle, 0) CAM_GET(camera_get_view_border_x, c->bx, 0)
CAM_GET(camera_get_view_border_y, c->by, 0) CAM_GET(camera_get_view_speed_x, c->sx, -1)
CAM_GET(camera_get_view_speed_y, c->sy, -1) CAM_GET(camera_get_view_target, c->target, -1)
BI(camera_set_view_pos) { UNUSED; Camera *c = cam_get(I(0)); if (c) { c->x = R(1); c->y = R(2); } *ret = rv_undef(); }
BI(camera_set_view_size) { UNUSED; Camera *c = cam_get(I(0)); if (c) { c->w = R(1); c->h = R(2); } *ret = rv_undef(); }
BI(camera_set_view_angle) { UNUSED; Camera *c = cam_get(I(0)); if (c) c->angle = R(1); *ret = rv_undef(); }
BI(camera_set_view_border) { UNUSED; Camera *c = cam_get(I(0)); if (c) { c->bx = R(1); c->by = R(2); } *ret = rv_undef(); }
BI(camera_set_view_speed) { UNUSED; Camera *c = cam_get(I(0)); if (c) { c->sx = R(1); c->sy = R(2); } *ret = rv_undef(); }
BI(camera_set_view_target) { UNUSED; Camera *c = cam_get(I(0)); if (c) c->target = (int)I(1); *ret = rv_undef(); }

/* ------------------------------------------------------ window / display */

BI(window_get_width) { UNUSED; *ret = rv_real(g_win_w); }
BI(window_get_height) { UNUSED; *ret = rv_real(g_win_h); }
BI(window_set_size)
{
	UNUSED;
	if (g_plat_window_size)
		g_plat_window_size((int)I(0), (int)I(1));
	*ret = rv_undef();
}
BI(window_get_fullscreen) { UNUSED; *ret = rv_bool(g_fullscreen); }
BI(window_set_fullscreen)
{
	UNUSED;
	g_fullscreen = B(0);
	if (g_plat_fullscreen)
		g_plat_fullscreen(g_fullscreen);
	*ret = rv_undef();
}
BI(display_get_gui_width) { UNUSED; *ret = rv_real(gui_max ? g_win_w / gui_xs : gui_w > 0 ? gui_w : g_win_w); }
BI(display_get_gui_height) { UNUSED; *ret = rv_real(gui_max ? g_win_h / gui_ys : gui_h > 0 ? gui_h : g_win_h); }
BI(display_set_gui_size) { UNUSED; gui_w = (int)I(0); gui_h = (int)I(1); gui_max = false; *ret = rv_undef(); }
BI(display_set_gui_maximise)
{
	UNUSED;
	gui_max = true;
	gui_xs = argc > 0 && R(0) > 0 ? R(0) : 1;
	gui_ys = argc > 1 && R(1) > 0 ? R(1) : 1;
	gui_xo = R(2);
	gui_yo = R(3);
	*ret = rv_undef();
}

/* -------------------------------------------------------- layer elements */

static RtLayer *layer_arg(VM *vm, RValue v)
{
	if (v.kind == VT_STRING)
		return layer_find_name(vm, v.s->text);
	return layer_find(vm, (int32_t)rv_to_int(v));
}

static LayerSprite *find_lsprite(VM *vm, int64_t id)
{
	for (int i = 0; i < vm->nlayers; i++) {
		RtLayer *L = &vm->layers[i];
		if (L->deleted) continue;
		for (int k = 0; k < L->nsprites; k++)
			if (L->sprites[k].id == id)
				return &L->sprites[k];
	}
	return NULL;
}

static LayerTile *find_ltile(VM *vm, int64_t id)
{
	for (int i = 0; i < vm->nlayers; i++) {
		RtLayer *L = &vm->layers[i];
		if (L->deleted) continue;
		for (int k = 0; k < L->nltiles; k++)
			if (L->ltiles[k].id == id)
				return &L->ltiles[k];
	}
	return NULL;
}

BI(layer_get_all_elements)
{
	UNUSED;
	RtLayer *L = layer_arg(vm, args[0]);
	GMArray *a = arr_new(0);
	if (L) {
		if (L->type == 1 || L->type == 4)
			arr_set(a, a->len, rv_real(L->id));
		for (int i = 0; i < L->nltiles; i++)
			arr_set(a, a->len, rv_real(L->ltiles[i].id));
		for (int i = 0; i < L->nsprites; i++)
			arr_set(a, a->len, rv_real(L->sprites[i].id));
	}
	*ret = rv_array(a);
}

BI(layer_get_element_type)
{
	UNUSED;
	int64_t id = I(0);
	/* layerelementtype_background 1, sprite 4, tilemap 5, tile 7 */
	if (find_lsprite(vm, id)) { *ret = rv_real(4); return; }
	if (find_ltile(vm, id)) { *ret = rv_real(7); return; }
	RtLayer *L = layer_find(vm, (int32_t)id);
	*ret = rv_real(!L ? 0 : L->type == 1 ? 1 : L->type == 4 ? 5 : 0);
}

BI(layer_sprite_get_id)
{
	UNUSED;
	RtLayer *L = layer_arg(vm, args[0]);
	const char *name = S(1);
	if (L)
		for (int i = 0; i < L->nsprites; i++)
			if (L->sprites[i].name && strcmp(L->sprites[i].name, name) == 0) {
				*ret = rv_real(L->sprites[i].id);
				return;
			}
	*ret = rv_real(-1);
}
#define LS_GET(name, expr, dflt) \
	BI(name) { UNUSED; LayerSprite *e = find_lsprite(vm, I(0)); *ret = rv_real(e ? (expr) : (dflt)); }
#define LS_SET(name, stmt) \
	BI(name) { UNUSED; LayerSprite *e = find_lsprite(vm, I(0)); if (e) { stmt; } *ret = rv_undef(); }
LS_GET(layer_sprite_get_x, e->x, 0) LS_GET(layer_sprite_get_y, e->y, 0)
LS_GET(layer_sprite_get_sprite, e->sprite, -1) LS_GET(layer_sprite_get_index, e->index, 0)
LS_GET(layer_sprite_get_alpha, e->alpha, 1) LS_GET(layer_sprite_get_xscale, e->sx, 1)
LS_GET(layer_sprite_get_yscale, e->sy, 1)
LS_SET(layer_sprite_x, e->x = R(1)) LS_SET(layer_sprite_y, e->y = R(1))
LS_SET(layer_sprite_alpha, e->alpha = R(1)) LS_SET(layer_sprite_change, e->sprite = (int)I(1))
LS_SET(layer_sprite_speed, e->speed = R(1)) LS_SET(layer_sprite_index, e->index = R(1))
LS_SET(layer_sprite_xscale, e->sx = R(1)) LS_SET(layer_sprite_yscale, e->sy = R(1))
LS_SET(layer_sprite_blend, e->blend = (uint32_t)I(1)) LS_SET(layer_sprite_angle, e->angle = R(1))
LS_SET(layer_sprite_destroy, e->visible = false; e->sprite = -1)

#define LT_GET(name, expr, dflt) \
	BI(name) { UNUSED; LayerTile *e = find_ltile(vm, I(0)); *ret = rv_real(e ? (expr) : (dflt)); }
LT_GET(layer_tile_get_x, e->x, 0) LT_GET(layer_tile_get_y, e->y, 0)
LT_GET(layer_tile_get_xscale, e->sx, 1) LT_GET(layer_tile_get_yscale, e->sy, 1)
LT_GET(layer_tile_get_sprite, e->sprite, -1) LT_GET(layer_tile_get_alpha, e->alpha, 1)
BI(layer_tile_get_region)
{
	UNUSED;
	LayerTile *e = find_ltile(vm, I(0));
	GMArray *a = arr_new(4);
	arr_set(a, 0, rv_real(e ? e->left : 0));
	arr_set(a, 1, rv_real(e ? e->top : 0));
	arr_set(a, 2, rv_real(e ? e->w : 0));
	arr_set(a, 3, rv_real(e ? e->h : 0));
	*ret = rv_array(a);
}
BI(layer_tile_visible) { UNUSED; LayerTile *e = find_ltile(vm, I(0)); if (e) e->visible = B(1); *ret = rv_undef(); }
BI(layer_tile_get_visible) { UNUSED; LayerTile *e = find_ltile(vm, I(0)); *ret = rv_bool(e && e->visible); }
BI(layer_tile_destroy) { UNUSED; LayerTile *e = find_ltile(vm, I(0)); if (e) { e->visible = false; e->id = -1; } *ret = rv_undef(); }
BI(layer_tile_x) { UNUSED; LayerTile *e = find_ltile(vm, I(0)); if (e) e->x = R(1); *ret = rv_undef(); }
BI(layer_tile_y) { UNUSED; LayerTile *e = find_ltile(vm, I(0)); if (e) e->y = R(1); *ret = rv_undef(); }
BI(layer_tile_alpha) { UNUSED; LayerTile *e = find_ltile(vm, I(0)); if (e) e->alpha = R(1); *ret = rv_undef(); }

const Builtin draw_builtins[] = {
	REG(draw_set_alpha), REG(draw_get_alpha), REG(draw_set_color), { "draw_set_colour", bi_draw_set_color },
	REG(draw_get_color), { "draw_get_colour", bi_draw_get_color }, REG(draw_set_font), REG(draw_get_font),
	REG(draw_set_halign), REG(draw_get_halign), REG(draw_set_valign), REG(draw_get_valign),
	REG(gpu_set_blendmode), REG(gpu_set_blendmode_ext), REG(gpu_set_blendenable), REG(gpu_set_texfilter),
	REG(gpu_set_texfilter_ext), REG(gpu_set_colorwriteenable), { "gpu_set_colourwriteenable", bi_gpu_set_colorwriteenable },
	REG(gpu_set_alphatestenable), REG(gpu_set_alphatestref),
	REG(draw_sprite), REG(draw_sprite_ext), REG(draw_self), REG(draw_sprite_part), REG(draw_sprite_part_ext),
	REG(draw_sprite_stretched), REG(draw_sprite_stretched_ext), REG(draw_sprite_tiled), REG(draw_sprite_tiled_ext),
	REG(sprite_get_texture), REG(sprite_get_uvs), REG(sprite_create_from_surface), REG(sprite_add), REG(sprite_delete),
	REG(draw_text), REG(draw_text_ext), REG(draw_text_transformed), REG(draw_text_ext_transformed),
	REG(draw_text_colour), { "draw_text_color", bi_draw_text_colour },
	REG(string_width), REG(string_height), REG(string_width_ext), REG(string_height_ext),
	REG(font_add), REG(font_add_enable_aa), REG(font_add_sprite_ext), REG(font_add_sprite), REG(font_get_info), REG(font_delete), REG(font_exists),
	REG(draw_rectangle), REG(draw_rectangle_colour), { "draw_rectangle_color", bi_draw_rectangle_colour },
	REG(draw_line), REG(draw_line_width), REG(draw_line_colour), { "draw_line_color", bi_draw_line_colour },
	REG(draw_circle), REG(draw_circle_colour), { "draw_circle_color", bi_draw_circle_colour },
	REG(draw_triangle), REG(draw_triangle_colour), { "draw_triangle_color", bi_draw_triangle_colour },
	REG(draw_healthbar), REG(draw_clear), REG(draw_clear_alpha),
	REG(surface_create), REG(surface_exists), REG(surface_free), REG(surface_get_width), REG(surface_get_height),
	REG(surface_resize), REG(surface_set_target), REG(surface_reset_target), REG(surface_get_target),
	REG(surface_get_texture), REG(surface_getpixel), REG(draw_surface), REG(draw_surface_ext),
	REG(draw_surface_stretched), REG(draw_surface_part), REG(application_surface_draw_enable),
	REG(shader_set), REG(shader_reset), REG(shader_current), REG(shader_is_compiled), REG(shader_get_uniform),
	REG(shader_get_sampler_index), REG(shader_set_uniform_f), REG(shader_set_uniform_i),
	REG(shader_set_uniform_f_array), REG(texture_set_stage), REG(texture_get_texel_width),
	REG(texture_get_texel_height), REG(texture_get_width), REG(texture_get_height), REG(texture_get_uvs),
	REG(texture_prefetch), REG(texture_flush),
	REG(camera_create), REG(camera_destroy), REG(view_get_camera), REG(view_set_camera), REG(view_get_visible),
	REG(view_set_visible), REG(view_get_xport), REG(view_get_yport), REG(view_get_wport), REG(view_get_hport),
	REG(view_get_surface_id), REG(view_set_xport), REG(view_set_yport), REG(view_set_wport), REG(view_set_hport),
	REG(view_set_surface_id),
	REG(camera_get_view_x), REG(camera_get_view_y), REG(camera_get_view_width), REG(camera_get_view_height),
	REG(camera_get_view_angle), REG(camera_get_view_border_x), REG(camera_get_view_border_y),
	REG(camera_get_view_speed_x), REG(camera_get_view_speed_y), REG(camera_get_view_target),
	REG(camera_set_view_pos), REG(camera_set_view_size), REG(camera_set_view_angle), REG(camera_set_view_border),
	REG(camera_set_view_speed), REG(camera_set_view_target),
	REG(window_get_width), REG(window_get_height), REG(window_set_size), REG(window_get_fullscreen),
	REG(window_set_fullscreen), REG(display_get_gui_width), REG(display_get_gui_height),
	REG(display_set_gui_size), REG(display_set_gui_maximise), { "display_set_gui_maximize", bi_display_set_gui_maximise },
	REG(layer_get_all_elements), REG(layer_get_element_type), REG(layer_sprite_get_id),
	REG(layer_sprite_get_x), REG(layer_sprite_get_y), REG(layer_sprite_get_sprite), REG(layer_sprite_get_index),
	REG(layer_sprite_get_alpha), REG(layer_sprite_get_xscale), REG(layer_sprite_get_yscale),
	REG(layer_sprite_x), REG(layer_sprite_y), REG(layer_sprite_alpha), REG(layer_sprite_change),
	REG(layer_sprite_speed), REG(layer_sprite_index), REG(layer_sprite_xscale), REG(layer_sprite_yscale),
	REG(layer_sprite_blend), REG(layer_sprite_angle), REG(layer_sprite_destroy),
	REG(layer_tile_get_x), REG(layer_tile_get_y), REG(layer_tile_get_xscale), REG(layer_tile_get_yscale),
	REG(layer_tile_get_sprite), REG(layer_tile_get_alpha), REG(layer_tile_get_region), REG(layer_tile_visible),
	REG(layer_tile_get_visible), REG(layer_tile_destroy), REG(layer_tile_x), REG(layer_tile_y), REG(layer_tile_alpha),
	{ NULL, NULL }
};
