/* Loads data.win: chunk table, strings, code, variables, functions, objects,
 * sprites and rooms. Variable and function reference chains in the bytecode
 * are resolved in place at load time. */
#include "gm.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef PT_VITA
#include <psp2/io/fcntl.h>
#endif

typedef struct NameMap {
	char **keys;
	int *vals;
	int cap, count;
} NameMap;

static uint32_t hash_str(const char *s)
{
	uint32_t h = 2166136261u;
	while (*s)
		h = (h ^ (uint8_t)*s++) * 16777619u;
	return h;
}

static int *nm_slot(NameMap *m, const char *key, bool *found)
{
	uint32_t h = hash_str(key) & (m->cap - 1);
	while (m->keys[h]) {
		if (strcmp(m->keys[h], key) == 0) {
			*found = true;
			return &m->vals[h];
		}
		h = (h + 1) & (m->cap - 1);
	}
	*found = false;
	return &m->vals[h];
}

static void nm_put(NameMap *m, const char *key, int val);

static void nm_grow(NameMap *m)
{
	NameMap old = *m;
	m->cap = old.cap ? old.cap * 2 : 1024;
	m->keys = calloc(m->cap, sizeof(char *));
	m->vals = calloc(m->cap, sizeof(int));
	m->count = 0;
	for (int i = 0; i < old.cap; i++)
		if (old.keys[i])
			nm_put(m, old.keys[i], old.vals[i]);
	free(old.keys);
	free(old.vals);
}

static void nm_put(NameMap *m, const char *key, int val)
{
	if ((m->count + 1) * 2 >= m->cap)
		nm_grow(m);
	bool found;
	int *slot = nm_slot(m, key, &found);
	if (!found) {
		int idx = (int)(slot - m->vals);
		m->keys[idx] = (char *)key;
		m->count++;
	}
	*slot = val;
}

static int nm_get(NameMap *m, const char *key)
{
	if (!m->cap)
		return -1;
	bool found;
	int *slot = nm_slot(m, key, &found);
	return found ? *slot : -1;
}

int name_id(GameData *gd, const char *name, bool create)
{
	int id = nm_get(gd->names, name);
	if (id >= 0 || !create)
		return id;
	if (gd->nvar_names == gd->cap_var_names) {
		gd->cap_var_names = gd->cap_var_names ? gd->cap_var_names * 2 : 4096;
		gd->var_names = realloc(gd->var_names, gd->cap_var_names * sizeof(char *));
	}
	char *copy = strdup(name);
	id = gd->nvar_names++;
	gd->var_names[id] = copy;
	nm_put(gd->names, copy, id);
	return id;
}

/* ------------------------------------------------------------ helpers */

static GameData *G;

static uint32_t u32(uint32_t o) { uint32_t v; memcpy(&v, G->file + o, 4); return v; }
static int32_t i32(uint32_t o) { int32_t v; memcpy(&v, G->file + o, 4); return v; }
static uint16_t u16(uint32_t o) { uint16_t v; memcpy(&v, G->file + o, 2); return v; }
static float f32(uint32_t o) { float v; memcpy(&v, G->file + o, 4); return v; }
static const char *str_at(uint32_t p) { return p ? (const char *)G->file + p : NULL; }

typedef struct { uint32_t start, size; } Chunk;
static Chunk chunks[64];
static char chunk_names[64][5];
static int nchunks;

static Chunk *chunk(const char *name)
{
	for (int i = 0; i < nchunks; i++)
		if (memcmp(chunk_names[i], name, 4) == 0)
			return &chunks[i];
	return NULL;
}

/* ------------------------------------------------------------ loaders */

static void load_strings(void)
{
	Chunk *c = chunk("STRG");
	int n = u32(c->start);
	G->strings = malloc(n * sizeof(char *));
	G->nstrings = n;
	for (int i = 0; i < n; i++)
		G->strings[i] = str_at(u32(c->start + 4 + i * 4) + 4);
}

static void load_code(void)
{
	Chunk *c = chunk("CODE");
	int n = u32(c->start);
	G->ncode = n;
	G->code = calloc(n, sizeof(CodeEntry));
	for (int i = 0; i < n; i++) {
		uint32_t p = u32(c->start + 4 + i * 4);
		CodeEntry *e = &G->code[i];
		e->name = str_at(u32(p));
		uint32_t len = u32(p + 4);
		e->locals = u16(p + 8);
		e->args = u16(p + 10) & 0x7fff;
		uint32_t blob = p + 12 + i32(p + 12);
		uint32_t off = u32(p + 16);
		e->code = G->file + blob + off;
		e->end = G->file + blob + len;
	}
}

static void load_scripts(void)
{
	Chunk *c = chunk("SCPT");
	int n = u32(c->start);
	G->nscripts = n;
	G->script_names = malloc(n * sizeof(char *));
	G->script_code = malloc(n * sizeof(int));
	G->script_ctor = calloc(n, sizeof(bool));
	G->code_script = malloc(G->ncode * sizeof(int));
	for (int i = 0; i < G->ncode; i++)
		G->code_script[i] = -1;
	for (int i = 0; i < n; i++) {
		uint32_t p = u32(c->start + 4 + i * 4);
		uint32_t code = u32(p + 4);
		G->script_names[i] = str_at(u32(p));
		G->script_ctor[i] = (code & 0x80000000u) != 0;
		G->script_code[i] = (int)(code & 0x7fffffff);
		if (G->script_code[i] < G->ncode)
			G->code_script[G->script_code[i]] = i;
	}

	Chunk *g = chunk("GLOB");
	G->nglobal_init = u32(g->start);
	G->global_init_code = malloc(G->nglobal_init * sizeof(int));
	for (int i = 0; i < G->nglobal_init; i++)
		G->global_init_code[i] = i32(g->start + 4 + i * 4);
}

int data_find_code(GameData *gd, const char *name)
{
	for (int i = 0; i < gd->ncode; i++)
		if (strcmp(gd->code[i].name, name) == 0)
			return i;
	return -1;
}

int data_find_script(GameData *gd, const char *name)
{
	for (int i = 0; i < gd->nscripts; i++)
		if (strcmp(gd->script_names[i], name) == 0)
			return i;
	return -1;
}

static void resolve_vars(void)
{
	Chunk *c = chunk("VARI");
	int n = (c->size - 12) / 20;   /* the chunk ends with padding */
	G->nvars = n;
	G->vars = calloc(n, sizeof(VarDef));
	for (int i = 0; i < n; i++) {
		uint32_t o = c->start + 12 + i * 20;
		VarDef *v = &G->vars[i];
		v->name = str_at(u32(o));
		v->inst_type = i32(o + 4);
		v->builtin = bvar_lookup(v->name);
		/* a local named like a builtin is still a local */
		if (v->inst_type == -7)
			v->builtin = -1;
		v->var_id = name_id(G, v->name, true);
		uint32_t occ = u32(o + 12), addr = u32(o + 16);
		for (uint32_t k = 0; k < occ; k++) {
			uint32_t w = u32(addr + 4);
			uint32_t next = w & 0x07ffffff;
			w = (w & 0xf8000000u) | (uint32_t)i;
			memcpy(G->file + addr + 4, &w, 4);
			addr += next;
		}
	}
}

static void resolve_funcs(void)
{
	Chunk *c = chunk("FUNC");
	int n = u32(c->start);
	G->nfuncs = n;
	G->funcs = calloc(n, sizeof(FuncDef));
	for (int i = 0; i < n; i++) {
		uint32_t o = c->start + 4 + i * 12;
		FuncDef *f = &G->funcs[i];
		f->name = str_at(u32(o));
		f->code = -1;
		f->builtin = -1;
		int script = data_find_script(G, f->name);
		if (script >= 0)
			f->code = G->script_code[script];
		else
			f->builtin = builtin_lookup(f->name);

		uint32_t occ = u32(o + 4), addr = u32(o + 8);
		for (uint32_t k = 0; k < occ; k++) {
			uint32_t next = u32(addr) & 0x07ffffff;
			uint32_t op = u32(addr - 4) >> 24;
			uint32_t w;
			if (op == 0xD9) {
				w = (uint32_t)i;                         /* call: FUNC index */
			} else {
				/* pushed function reference */
				w = script >= 0 ? (uint32_t)script : (uint32_t)(FUNCREF_BUILTIN_BASE + i);
			}
			memcpy(G->file + addr, &w, 4);
			addr += next;
		}
	}
}

static void load_objects(void)
{
	Chunk *c = chunk("OBJT");
	int n = u32(c->start);
	G->nobjects = n;
	G->objects = calloc(n, sizeof(GMObjectDef));
	for (int i = 0; i < n; i++) {
		uint32_t p = u32(c->start + 4 + i * 4);
		GMObjectDef *ob = &G->objects[i];
		ob->name = str_at(u32(p));
		ob->sprite = i32(p + 4);
		ob->visible = u32(p + 8) != 0;
		ob->solid = u32(p + 16) != 0;
		ob->depth = i32(p + 20);
		ob->persistent = u32(p + 24) != 0;
		ob->parent = i32(p + 28);
		if (ob->parent < 0 || ob->parent >= n)
			ob->parent = -1;
		ob->mask = i32(p + 32);
		uint32_t nverts = u32(p + 0x44);
		uint32_t evlist = p + 0x54 + nverts * 8;
		int ntypes = u32(evlist);
		int count = 0;
		for (int t = 0; t < ntypes; t++)
			count += u32(u32(evlist + 4 + t * 4));
		ob->events = calloc(count ? count : 1, sizeof(ObjEvent));
		for (int t = 0; t < ntypes; t++) {
			uint32_t el = u32(evlist + 4 + t * 4);
			int ne = u32(el);
			for (int e = 0; e < ne; e++) {
				uint32_t ep = u32(el + 4 + e * 4);
				ObjEvent *ev = &ob->events[ob->nevents++];
				ev->type = t;
				ev->sub = (int)u32(ep);
				ev->code = -1;
				uint32_t acts = ep + 4;
				if (u32(acts) > 0)
					ev->code = i32(u32(acts + 4) + 32);
			}
		}
	}
}

int data_find_object(GameData *gd, const char *name)
{
	for (int i = 0; i < gd->nobjects; i++)
		if (strcmp(gd->objects[i].name, name) == 0)
			return i;
	return -1;
}

/* TPAG: texture page items. Sprites, tilesets and fonts refer to them by
 * file offset; the offsets are mapped to indices here. */
static uint32_t *item_offsets;   /* sorted */
static int *item_index_sorted;

static int cmp_u32_idx(const void *a, const void *b)
{
	uint32_t x = item_offsets[*(const int *)a], y = item_offsets[*(const int *)b];
	return x < y ? -1 : x > y;
}

static void load_tpag(void)
{
	Chunk *c = chunk("TPAG");
	int n = u32(c->start);
	G->nitems = n;
	G->cap_items = n + 256;
	G->items = calloc(G->cap_items, sizeof(TexItem));
	item_offsets = malloc(n * sizeof(uint32_t));
	item_index_sorted = malloc(n * sizeof(int));
	for (int i = 0; i < n; i++) {
		uint32_t p = u32(c->start + 4 + i * 4);
		item_offsets[i] = p;
		item_index_sorted[i] = i;
		TexItem *t = &G->items[i];
		t->sx = u16(p); t->sy = u16(p + 2); t->sw = u16(p + 4); t->sh = u16(p + 6);
		t->tx = u16(p + 8); t->ty = u16(p + 10); t->tw = u16(p + 12); t->th = u16(p + 14);
		t->bw = u16(p + 16); t->bh = u16(p + 18);
		t->tex = (int16_t)u16(p + 20);
	}
	qsort(item_index_sorted, n, sizeof(int), cmp_u32_idx);
}

static int item_at(uint32_t off)
{
	int lo = 0, hi = G->nitems - 1;
	while (lo <= hi) {
		int mid = (lo + hi) / 2;
		uint32_t v = item_offsets[item_index_sorted[mid]];
		if (v == off)
			return item_index_sorted[mid];
		if (v < off) lo = mid + 1; else hi = mid - 1;
	}
	return -1;
}

static void load_pages(void)
{
	Chunk *c = chunk("TXTR");
	int n = u32(c->start);
	G->npages = n;
	G->pages = calloc(n ? n : 1, sizeof(TexPage));
	for (int i = 0; i < n; i++) {
		uint32_t p = u32(c->start + 4 + i * 4);
		TexPage *pg = &G->pages[i];
		pg->len = u32(p + 8);
		pg->w = u32(p + 12);
		pg->h = u32(p + 16);
		pg->blob = u32(p + 24);
	}
}

static void load_tilesets(void)
{
	Chunk *c = chunk("BGND");
	int n = u32(c->start);
	G->ntilesets = n;
	G->tilesets = calloc(n ? n : 1, sizeof(Tileset));
	for (int i = 0; i < n; i++) {
		uint32_t p = u32(c->start + 4 + i * 4);
		Tileset *t = &G->tilesets[i];
		t->name = str_at(u32(p));
		t->item = item_at(u32(p + 16));
		t->tile_w = u32(p + 24);
		t->tile_h = u32(p + 28);
		t->border_x = u32(p + 32);
		t->border_y = u32(p + 36);
		t->columns = u32(p + 40);
		t->frames = u32(p + 44);
		t->count = u32(p + 48);
		uint32_t lo = u32(p + 56), hi = u32(p + 60);
		t->frame_time = (int64_t)(((uint64_t)hi << 32) | lo);
		t->ids = (const uint32_t *)(G->file + p + 64);
		if (t->columns <= 0)
			t->columns = 1;
		if (t->frames <= 0)
			t->frames = 1;
	}
}

static void load_fonts(void)
{
	Chunk *c = chunk("FONT");
	int n = u32(c->start);
	G->nfonts = n;
	G->fonts = calloc(n ? n : 1, sizeof(FontDef));
	for (int i = 0; i < n; i++) {
		uint32_t p = u32(c->start + 4 + i * 4);
		FontDef *f = &G->fonts[i];
		f->name = str_at(u32(p));
		f->size = f32(p + 8);
		if (f->size < 0)
			f->size = -f->size;
		f->first = u16(p + 20);
		f->last = u32(p + 24);
		f->item = item_at(u32(p + 28));
		f->sx = f32(p + 32);
		f->sy = f32(p + 36);
		f->ascender_offset = i32(p + 40);
		f->ascender = i32(p + 44);
		int ng = u32(p + 48);
		f->nglyphs = ng;
		f->glyphs = calloc(ng ? ng : 1, sizeof(Glyph));
		for (int g = 0; g < ng; g++) {
			uint32_t q = u32(p + 52 + g * 4);
			Glyph *gl = &f->glyphs[g];
			gl->ch = u16(q);
			gl->x = u16(q + 2);
			gl->y = u16(q + 4);
			gl->w = u16(q + 6);
			gl->h = u16(q + 8);
			gl->shift = (int16_t)u16(q + 10);
			gl->offset = (int16_t)u16(q + 12);
		}
	}
}

static void load_shaders(void)
{
	Chunk *c = chunk("SHDR");
	int n = u32(c->start);
	G->nshaders = n;
	G->shaders = calloc(n ? n : 1, sizeof(ShaderDef));
	for (int i = 0; i < n; i++) {
		uint32_t p = u32(c->start + 4 + i * 4);
		ShaderDef *s = &G->shaders[i];
		s->name = str_at(u32(p));
		s->es_vs = str_at(u32(p + 8));
		s->es_fs = str_at(u32(p + 12));
		s->vs = str_at(u32(p + 16));
		s->fs = str_at(u32(p + 20));
	}
}

static void load_sprites(void)
{
	Chunk *c = chunk("SPRT");
	int n = u32(c->start);
	G->nsprites = n;
	G->sprites = calloc(n, sizeof(Sprite));
	for (int i = 0; i < n; i++) {
		uint32_t p = u32(c->start + 4 + i * 4);
		Sprite *s = &G->sprites[i];
		s->name = str_at(u32(p));
		s->width = u32(p + 4);
		s->height = u32(p + 8);
		s->bbox_left = i32(p + 12);
		s->bbox_right = i32(p + 16);
		s->bbox_bottom = i32(p + 20);
		s->bbox_top = i32(p + 24);
		s->origin_x = i32(p + 48);
		s->origin_y = i32(p + 52);
		s->speed = 1;
		s->speed_type = 1;
		uint32_t o = p + 56;
		if (i32(o) == -1) {
			uint32_t ver = u32(o + 4);
			o += 12;
			if (ver >= 2) {
				s->speed = f32(o);
				s->speed_type = u32(o + 4);
				o += 8;
			}
			if (ver >= 3) {
				uint32_t ns = u32(o + 4);
				if (ns && i32(ns + 16)) {
					s->nineslice = true;
					for (int k = 0; k < 4; k++)
						s->ns_border[k] = i32(ns + k * 4);
					for (int k = 0; k < 5; k++)
						s->ns_mode[k] = i32(ns + 20 + k * 4);
				}
				o += 8;
			}
		}
		s->nframes = u32(o);
		s->frames = malloc((s->nframes ? s->nframes : 1) * sizeof(int));
		for (int f = 0; f < s->nframes; f++)
			s->frames[f] = item_at(u32(o + 4 + f * 4));
		o += 4 + s->nframes * 4;
		s->sep_masks = u32(p + 44);
		s->nmasks = u32(o);
		s->mask_stride = (s->width + 7) / 8;
		s->masks = s->nmasks ? G->file + o + 4 : NULL;
	}
}

static void load_rooms(void)
{
	Chunk *c = chunk("ROOM");
	int n = u32(c->start);
	G->nrooms = n;
	G->rooms = calloc(n, sizeof(Room));
	for (int i = 0; i < n; i++) {
		uint32_t p = u32(c->start + 4 + i * 4);
		Room *r = &G->rooms[i];
		r->name = str_at(u32(p));
		r->width = u32(p + 8);
		r->height = u32(p + 12);
		r->speed = u32(p + 16);
		r->persistent = u32(p + 20) != 0;
		r->bg_color = u32(p + 24);
		r->draw_bg_color = u32(p + 28) != 0;
		r->creation_code = i32(p + 32);
		r->flags = u32(p + 36);

		uint32_t vl = u32(p + 44);
		int nv = u32(vl);
		for (int k = 0; k < nv && k < 8; k++) {
			uint32_t q = u32(vl + 4 + k * 4);
			RoomView *v = &r->views[k];
			v->enabled = u32(q) != 0;
			v->vx = i32(q + 4); v->vy = i32(q + 8); v->vw = i32(q + 12); v->vh = i32(q + 16);
			v->px = i32(q + 20); v->py = i32(q + 24); v->pw = i32(q + 28); v->ph = i32(q + 32);
			v->bx = i32(q + 36); v->by = i32(q + 40); v->sx = i32(q + 44); v->sy = i32(q + 48);
			v->follow = i32(q + 52);
		}

		uint32_t il = u32(p + 48);
		r->ninsts = u32(il);
		r->insts = calloc(r->ninsts ? r->ninsts : 1, sizeof(RoomInst));
		for (int k = 0; k < r->ninsts; k++) {
			uint32_t q = u32(il + 4 + k * 4);
			RoomInst *ri = &r->insts[k];
			ri->x = i32(q);
			ri->y = i32(q + 4);
			ri->object = i32(q + 8);
			ri->id = i32(q + 12);
			ri->creation_code = i32(q + 16);
			ri->sx = f32(q + 20);
			ri->sy = f32(q + 24);
			ri->image_speed = f32(q + 28);
			ri->image_index = i32(q + 32);
			ri->color = u32(q + 36);
			ri->rotation = f32(q + 40);
			ri->pre_create_code = i32(q + 44);
		}

		uint32_t ll = u32(p + 88);
		r->nlayers = u32(ll);
		r->layers = calloc(r->nlayers ? r->nlayers : 1, sizeof(RoomLayer));
		for (int k = 0; k < r->nlayers; k++) {
			uint32_t q = u32(ll + 4 + k * 4);
			RoomLayer *L = &r->layers[k];
			L->name = str_at(u32(q));
			L->id = u32(q + 4);
			L->type = u32(q + 8);
			L->depth = i32(q + 12);
			L->x = f32(q + 16);
			L->y = f32(q + 20);
			L->hspeed = f32(q + 24);
			L->vspeed = f32(q + 28);
			L->visible = u32(q + 32) != 0;
			L->data = q + 48;
		}
	}
}

static void load_gen8(void)
{
	Chunk *c = chunk("GEN8");
	uint32_t g = c->start;
	G->bytecode = G->file[g + 1];
	G->name = str_at(u32(g + 0x28));
	G->win_w = u32(g + 0x3c);
	G->win_h = u32(g + 0x40);
	G->nroom_order = u32(g + 0x80);
	G->room_order = malloc(G->nroom_order * sizeof(int));
	for (int i = 0; i < G->nroom_order; i++)
		G->room_order[i] = u32(g + 0x84 + i * 4);
}

bool g_quiet;   /* the builder sets it (builder/program/translate.c) */

GameData *data_load(const char *path)
{
	FILE *f = fopen(path, "rb");
	if (!f) {
		fprintf(stderr, "cannot open %s\n", path);
		return NULL;
	}
	fseek(f, 0, SEEK_END);
	long size = ftell(f);
	fseek(f, 0, SEEK_SET);
	uint8_t form[8];
	if (size < 16 || fread(form, 1, 8, f) != 8 || memcmp(form, "FORM", 4) != 0) {
		fclose(f);
		fprintf(stderr, "%s is not a GameMaker data file\n", path);
		return NULL;
	}
	/* chunk headers, read without loading the file */
	nchunks = 0;
	uint32_t off = 8, txtr = 0;
	while (off + 8 <= (uint32_t)size && nchunks < 64) {
		uint8_t h[8];
		fseek(f, off, SEEK_SET);
		if (fread(h, 1, 8, f) != 8)
			break;
		memcpy(chunk_names[nchunks], h, 4);
		chunk_names[nchunks][4] = 0;
		chunks[nchunks].start = off + 8;
		chunks[nchunks].size = h[4] | h[5] << 8 | h[6] << 16 | (uint32_t)h[7] << 24;
		if (memcmp(h, "TXTR", 4) == 0)
			txtr = off + 8;
		off += 8 + chunks[nchunks].size;
		nchunks++;
	}
	/* With a texture pack the page images are not needed: read the file only
	 * up to the TXTR chunk's table (the images are its last 27 MB). */
	long want = size;
	bool use_pack = false;
	if (g_pack_path && txtr) {
		FILE *pk = fopen(g_pack_path, "rb");
		if (pk) {
			fclose(pk);
			uint8_t cnt[4];
			fseek(f, txtr, SEEK_SET);
			if (fread(cnt, 1, 4, f) == 4) {
				uint32_t n = cnt[0] | cnt[1] << 8 | cnt[2] << 16 | (uint32_t)cnt[3] << 24;
				want = txtr + 4 + (long)n * 4 + (long)n * 64;   /* pointers + entries */
				if (want > size)
					want = size;
				use_pack = true;
			}
		} else {
			fprintf(stderr, "no texture pack at %s; using the pages in data.win\n", g_pack_path);
		}
	}
	G = calloc(1, sizeof(GameData));
	G->file = malloc(want);
	G->size = want;
	G->datawin_size = (uint32_t)size;
	uint64_t read_t0 = plat_time_us();
#ifdef PT_VITA
	/* straight sceIoRead in big chunks: newlib's fread of ~65 MB was the bulk of a ~19 s
	 * load on the console */
	fclose(f);
	{
		SceUID fd = sceIoOpen(path, SCE_O_RDONLY, 0);
		long got = 0;
		while (fd >= 0 && got < want) {
			int chunk = want - got > (4 << 20) ? (4 << 20) : (int)(want - got);
			int r = sceIoRead(fd, (char *)G->file + got, chunk);
			if (r <= 0)
				break;
			got += r;
		}
		if (fd >= 0)
			sceIoClose(fd);
		if (got != want) {
			fprintf(stderr, "short read on %s\n", path);
			return NULL;
		}
	}
#else
	fseek(f, 0, SEEK_SET);
	if (fread(G->file, 1, want, f) != (size_t)want) {
		fclose(f);
		fprintf(stderr, "short read on %s\n", path);
		return NULL;
	}
	fclose(f);
#endif
	if (!g_quiet)
		fprintf(stderr, "read %.1f MB of data.win in %.2f s\n", want / 1048576.0, (plat_time_us() - read_t0) / 1e6);
	G->names = calloc(1, sizeof(NameMap));

	load_gen8();
	load_strings();
	load_code();
	load_scripts();
	resolve_vars();
	resolve_funcs();
	load_objects();
	load_tpag();
	load_pages();
	load_sprites();
	load_tilesets();
	load_fonts();
	load_shaders();
	load_rooms();
	if (use_pack && !pack_open(G, g_pack_path, (uint32_t)size)) {
		fprintf(stderr, "the texture pack cannot be used with this data.win\n");
		return NULL;
	}
	return G;
}

const char *g_pack_path;
