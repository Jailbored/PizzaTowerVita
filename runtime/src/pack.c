/* Texture pack (pt.pak): the game's texture pages regrouped into small
 * per-asset atlases, so a console can load only the sprites in use.
 *
 * The PC converter (ptconvert) decodes data.win's pages and writes the pack;
 * the runtime opens it instead of the pages. Every texture page item (TPAG)
 * is moved to an atlas, and the runtime's texture ids 0..natlas-1 then name
 * atlases instead of pages, so the draw code does not change.
 *
 * File layout (little endian):
 *   header   "PTPK", u32 version, u32 nitems, u32 natlas, u32 items_off,
 *            u32 atlas_off, u32 datawin_size, u32 tpag_offset_check
 *   items    nitems x { u32 atlas (0xffffffff = none), u16 x, u16 y }
 *   atlases  natlas x { u16 w, u16 h, u8 format, u8 pad[3], u32 off, u32 len, u32 group }
 *   data     format 0: w*h RGBA8; format 1: 256 RGBA8 palette entries, then w*h indices
 *
 * Every item keeps its size; only its texture and position change. Around each goes a
 * 1 pixel ring of its own edge pixels, as on the game's pages, and a 1 pixel transparent
 * gap separates the items of an atlas. Pictures repeated edge to edge need the ring: one
 * drawn at exactly half a pixel can sample one texel past its image. Without it that was
 * a black line across the tower's dark escape rooms while the screen shook (tilesets and
 * room backgrounds, the first to get it) and a white line flashing in the level doors'
 * scrolling pictures (any sprite the game's code draws tiled).
 */
#include "gm.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef PT_VITA
#include <psp2/io/fcntl.h>
#endif

int gm_qoi_decode(const uint8_t *in, int in_len, uint8_t *out, int out_len);
uint8_t *bz2_decompress(const uint8_t *in, size_t len, size_t hint, size_t *out_len);

#define PACK_VERSION 2           /* 2: atlases may be LZ4 blocks (codec byte); 1 is still read */
#define ATLAS_MAX 2048          /* atlases grow to this size; bigger items get their own */
#define ITEM_REC 8
#define ATLAS_REC 20

/* ------------------------------------------------------------ LZ4 blocks */

/* Atlases are stored as LZ4 blocks (the standard block format, written and read here):
 * sprite atlases are mostly transparent, so they shrink ~10x, and the memory card read
 * was what made a page load take 30-100 ms on the console. Decoding runs at memcpy-like
 * speed. */
static size_t lz4_bound(size_t n) { return n + n / 255 + 16; }

static uint8_t *lz4_put_len(uint8_t *op, size_t l)
{
	while (l >= 255) {
		*op++ = 255;
		l -= 255;
	}
	*op++ = (uint8_t)l;
	return op;
}

static size_t lz4_compress(const uint8_t *src, size_t n, uint8_t *dst)
{
	enum { HBITS = 16 };
	static uint32_t ht[1 << HBITS];   /* position + 1 of the last 4 bytes with this hash */
	memset(ht, 0, sizeof ht);
	uint8_t *op = dst;
	size_t anchor = 0, ip = 0;
	size_t mflimit = n > 12 ? n - 12 : 0;   /* the format's end rules: matches start before */
	size_t mlimit = n > 5 ? n - 5 : 0;      /* n - 12 and end by n - 5 */
	while (ip < mflimit) {
		uint32_t seq;
		memcpy(&seq, src + ip, 4);
		uint32_t h = (seq * 2654435761u) >> (32 - HBITS);
		size_t ref = ht[h];
		ht[h] = (uint32_t)ip + 1;
		if (!ref || ip - (ref - 1) > 65535 || memcmp(src + ref - 1, src + ip, 4) != 0) {
			ip++;
			continue;
		}
		ref--;
		size_t mlen = 4;
		while (ip + mlen < mlimit && src[ref + mlen] == src[ip + mlen])
			mlen++;
		size_t lit = ip - anchor, ml = mlen - 4, off = ip - ref;
		uint8_t *tok = op++;
		*tok = (uint8_t)((lit >= 15 ? 15 : lit) << 4 | (ml >= 15 ? 15 : ml));
		if (lit >= 15)
			op = lz4_put_len(op, lit - 15);
		memcpy(op, src + anchor, lit);
		op += lit;
		*op++ = (uint8_t)off;
		*op++ = (uint8_t)(off >> 8);
		if (ml >= 15)
			op = lz4_put_len(op, ml - 15);
		ip += mlen;
		anchor = ip;
	}
	size_t lit = n - anchor;
	*op++ = (uint8_t)((lit >= 15 ? 15 : lit) << 4);
	if (lit >= 15)
		op = lz4_put_len(op, lit - 15);
	memcpy(op, src + anchor, lit);
	op += lit;
	return (size_t)(op - dst);
}

static bool lz4_decompress(const uint8_t *src, size_t n, uint8_t *dst, size_t raw)
{
	const uint8_t *ip = src, *iend = src + n;
	uint8_t *op = dst, *oend = dst + raw;
	while (ip < iend) {
		unsigned tok = *ip++;
		size_t lit = tok >> 4;
		if (lit == 15) {
			unsigned b;
			do {
				if (ip >= iend)
					return false;
				b = *ip++;
				lit += b;
			} while (b == 255);
		}
		if ((size_t)(iend - ip) < lit || (size_t)(oend - op) < lit)
			return false;
		memcpy(op, ip, lit);
		op += lit;
		ip += lit;
		if (ip >= iend)
			break;   /* the last sequence has literals only */
		if (iend - ip < 2)
			return false;
		size_t off = (size_t)ip[0] | (size_t)ip[1] << 8;
		ip += 2;
		size_t ml = tok & 15;
		if (ml == 15) {
			unsigned b;
			do {
				if (ip >= iend)
					return false;
				b = *ip++;
				ml += b;
			} while (b == 255);
		}
		ml += 4;
		if (off == 0 || off > (size_t)(op - dst) || (size_t)(oend - op) < ml)
			return false;
		const uint8_t *m = op - off;
		if (off == 1)
			memset(op, *m, ml);   /* runs (transparent rows) */
		else if (off >= ml)
			memcpy(op, m, ml);
		else
			for (size_t k = 0; k < ml; k++)
				op[k] = m[k];
		op += ml;
	}
	return op == oend;
}

/* ------------------------------------------------------------ page decode */

uint8_t *page_pixels(GameData *gd, int i)
{
	TexPage *pg = &gd->pages[i];
	if (!pg->len || pg->blob + pg->len > gd->size)
		return NULL;
	const uint8_t *blob = gd->file + pg->blob;
	if (pg->len < 12 || memcmp(blob, "2zoq", 4) != 0) {
		fprintf(stderr, "[tex] page %d: unsupported format %.4s\n", i, blob);
		return NULL;
	}
	uint32_t hint;
	memcpy(&hint, blob + 8, 4);
	size_t qlen;
	uint8_t *q = bz2_decompress(blob + 12, pg->len - 12, hint, &qlen);
	if (!q) {
		fprintf(stderr, "[tex] page %d: bzip2 data is damaged\n", i);
		return NULL;
	}
	size_t npx = (size_t)pg->w * pg->h * 4;
	uint8_t *px = malloc(npx);
	int r = gm_qoi_decode(q, (int)qlen, px, (int)npx);
	free(q);
	if (r < 0) {
		fprintf(stderr, "[tex] page %d: image data is damaged\n", i);
		free(px);
		return NULL;
	}
	return px;
}

static void put16(uint8_t *p, uint32_t v) { p[0] = v; p[1] = v >> 8; }
static void put32(uint8_t *p, uint32_t v) { p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24; }
static uint32_t get16(const uint8_t *p) { return p[0] | p[1] << 8; }
static uint32_t get32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }

/* a check value tying a pack to its data.win: the TPAG item count and sizes */
static uint32_t tpag_check(GameData *gd)
{
	uint32_t h = 2166136261u;
	for (int i = 0; i < gd->nitems; i++) {
		TexItem *t = &gd->items[i];
		uint32_t v[3] = { (uint32_t)t->sw, (uint32_t)t->sh, (uint32_t)t->tex };
		for (int k = 0; k < 3; k++)
			h = (h ^ v[k]) * 16777619u;
	}
	return h;
}

/* ================================================================ writer */

typedef struct {
	int item;           /* representative TPAG item */
	int w, h;
	int atlas, x, y;
	int pad;            /* width of the ring of edge pixels around it (x, y stay the image's) */
} Place;

typedef struct {
	int page, sx, sy, sw, sh;
	int place;
} Key;

/* page cache for the converter: decoded pages, least recently used dropped */
#define PAGE_CACHE 24
static struct { int page; uint8_t *px; unsigned use; } cache[PAGE_CACHE];
static unsigned cache_clock;

static const uint8_t *cached_page(GameData *gd, int page)
{
	int victim = 0;
	for (int i = 0; i < PAGE_CACHE; i++) {
		if (cache[i].px && cache[i].page == page) {
			cache[i].use = ++cache_clock;
			return cache[i].px;
		}
		if (!cache[i].px || cache[i].use < cache[victim].use)
			victim = i;
		if (!cache[i].px)
			break;
	}
	free(cache[victim].px);
	cache[victim].px = page_pixels(gd, page);
	cache[victim].page = page;
	cache[victim].use = ++cache_clock;
	return cache[victim].px;
}

static int cmp_place_h(const void *a, const void *b)
{
	const Place *x = *(Place *const *)a, *y = *(Place *const *)b;
	if (x->h != y->h)
		return y->h - x->h;
	if (x->w != y->w)
		return y->w - x->w;
	return x->item - y->item;   /* a full order: every qsort gives the same pack */
}

/* colour count up to 257 with a small open-addressing set */
static int build_palette(const uint8_t *px, int npx, uint32_t *pal, uint8_t *idx)
{
	enum { HS = 1024 };
	uint32_t keys[HS];
	int16_t vals[HS];
	memset(vals, -1, sizeof vals);
	int n = 0;
	for (int i = 0; i < npx; i++) {
		uint32_t c;
		memcpy(&c, px + i * 4, 4);
		if ((c >> 24) == 0)
			c = 0;                       /* all fully transparent pixels are one colour */
		uint32_t hsh = (c * 2654435761u) >> 22;
		for (;;) {
			if (vals[hsh] < 0) {
				if (n == 256)
					return 257;
				keys[hsh] = c;
				vals[hsh] = (int16_t)n;
				pal[n++] = c;
				break;
			}
			if (keys[hsh] == c)
				break;
			hsh = (hsh + 1) & (HS - 1);
		}
		if (idx)
			idx[i] = (uint8_t)vals[hsh];
	}
	return n;
}

/* one image of an atlas: copied from (sx, sy) of a page to (x, y), its ring of edge pixels around it */
typedef struct {
	int page, sx, sy, w, h, x, y, pad;
} Blit;

/* draws an atlas from its images and compresses it; the caller frees *out */
static void atlas_render(const Blit *list, int n, int w, int h, const uint8_t *(*page_of)(int page, int *width),
                         uint8_t **out, uint32_t *out_len, int *fmt, int *codec)
{
	uint8_t *px = calloc((size_t)w * h, 4);
	for (int i = 0; i < n; i++) {
		const Blit *p = &list[i];
		int pw;
		const uint8_t *page = page_of(p->page, &pw);
		if (!page)
			continue;
		for (int y = 0; y < p->h; y++)
			memcpy(px + ((size_t)(p->y + y) * w + p->x) * 4, page + ((size_t)(p->sy + y) * pw + p->sx) * 4,
			       (size_t)p->w * 4);
		if (p->pad && p->w > 0 && p->h > 0) {
			/* the ring: top and bottom rows, then left and right columns (corners included) */
			memcpy(px + ((size_t)(p->y - 1) * w + p->x) * 4, px + ((size_t)p->y * w + p->x) * 4, (size_t)p->w * 4);
			memcpy(px + ((size_t)(p->y + p->h) * w + p->x) * 4, px + ((size_t)(p->y + p->h - 1) * w + p->x) * 4,
			       (size_t)p->w * 4);
			for (int y = p->y - 1; y <= p->y + p->h; y++) {
				uint8_t *row = px + (size_t)y * w * 4;
				memcpy(row + (size_t)(p->x - 1) * 4, row + (size_t)p->x * 4, 4);
				memcpy(row + (size_t)(p->x + p->w) * 4, row + (size_t)(p->x + p->w - 1) * 4, 4);
			}
		}
	}
	uint32_t pal[256];
	uint8_t *raw = malloc(1024 + (size_t)w * h);
	size_t raw_len;
	int ncol = build_palette(px, w * h, pal, raw + 1024);
	if (ncol <= 256) {
		raw_len = 1024 + (size_t)w * h;
		memset(raw, 0, 1024);
		memcpy(raw, pal, (size_t)ncol * 4);
		free(px);
		*fmt = 1;
	} else {
		raw_len = (size_t)w * h * 4;
		free(raw);
		raw = px;
		*fmt = 0;
	}
	uint8_t *z = malloc(lz4_bound(raw_len));
	size_t zlen = lz4_compress(raw, raw_len, z);
	if (zlen < raw_len) {
		free(raw);
		*out = z;
		*out_len = (uint32_t)zlen;
		*codec = 1;
	} else {
		free(z);
		*out = raw;
		*out_len = (uint32_t)raw_len;
		*codec = 0;
	}
}

typedef struct {
	FILE *f;
	uint32_t pos;
	uint8_t *recs;       /* atlas records */
	int natlas, cap;
	uint64_t raw_bytes, written_bytes;
	int n_p8, n_rgba;
	/* set by the web builder: gets each atlas' images instead of having them drawn and written */
	void (*plan)(const Blit *list, int n, int w, int h);
	uint8_t *items;      /* the item table, once everything is placed */
	int nplaces;
} Out;

static GameData *page_gd;

static const uint8_t *page_of_cache(int page, int *width)
{
	*width = page_gd->pages[page].w;
	return cached_page(page_gd, page);
}

static void write_atlas(Out *o, GameData *gd, Place **list, int n, int w, int h, int group)
{
	Blit *b = malloc((size_t)n * sizeof(Blit));
	for (int i = 0; i < n; i++) {
		Place *p = list[i];
		TexItem *t = &gd->items[p->item];
		b[i] = (Blit){ t->tex, t->sx, t->sy, p->w, p->h, p->x, p->y, p->pad };
	}
	uint32_t off = o->pos, len = 0;
	int fmt = 0, codec = 0;
	if (o->plan) {
		o->plan(b, n, w, h);
	} else {
		uint8_t *z;
		page_gd = gd;
		atlas_render(b, n, w, h, page_of_cache, &z, &len, &fmt, &codec);
		fwrite(z, 1, len, o->f);
		free(z);
		o->n_p8 += fmt == 1;
		o->n_rgba += fmt == 0;
	}
	free(b);
	o->pos += len;
	o->raw_bytes += (uint64_t)w * h * 4;
	o->written_bytes += len;
	if (o->natlas == o->cap) {
		o->cap = o->cap ? o->cap * 2 : 1024;
		o->recs = realloc(o->recs, (size_t)o->cap * ATLAS_REC);
	}
	uint8_t *r = o->recs + (size_t)o->natlas * ATLAS_REC;
	memset(r, 0, ATLAS_REC);
	put16(r, w);
	put16(r + 2, h);
	r[4] = (uint8_t)fmt;
	r[5] = (uint8_t)codec;
	put32(r + 8, off);
	put32(r + 12, len);
	put32(r + 16, group);
	o->natlas++;
}

/* shelf-packs one group's places into atlases and writes them */
static void pack_group(Out *o, GameData *gd, Place **list, int n, int group)
{
	qsort(list, n, sizeof(Place *), cmp_place_h);
	int start = 0;
	while (start < n) {
		/* an item wider or taller than the atlas size gets an atlas of its own */
		Place *q = list[start];
		if (q->w + 2 * q->pad > ATLAS_MAX || q->h + 2 * q->pad > ATLAS_MAX) {
			q->atlas = o->natlas;
			q->x = q->y = q->pad;
			write_atlas(o, gd, &list[start], 1, q->w + 2 * q->pad, q->h + 2 * q->pad, group);
			start++;
			continue;
		}
		int x = 0, y = 0, shelf_h = 0, used_w = 0, end = start;
		while (end < n) {
			Place *p = list[end];
			int cw = p->w + 2 * p->pad, ch = p->h + 2 * p->pad;   /* its cell, ring included */
			if (cw > ATLAS_MAX || ch > ATLAS_MAX)
				break;
			if (x + cw > ATLAS_MAX) {
				y += shelf_h + 1;
				x = 0;
				shelf_h = 0;
			}
			if (y + ch > ATLAS_MAX)
				break;
			p->atlas = o->natlas;
			p->x = x + p->pad;
			p->y = y + p->pad;
			x += cw + 1;
			if (ch > shelf_h)
				shelf_h = ch;
			if (x - 1 > used_w)
				used_w = x - 1;
			end++;
		}
		write_atlas(o, gd, &list[start], end - start, used_w, y + shelf_h, group);
		start = end;
	}
}

static int cmp_key(const void *a, const void *b)
{
	const Key *x = a, *y = b;
	if (x->page != y->page) return x->page - y->page;
	if (x->sy != y->sy) return x->sy - y->sy;
	if (x->sx != y->sx) return x->sx - y->sx;
	if (x->sw != y->sw) return x->sw - y->sw;
	if (x->sh != y->sh) return x->sh - y->sh;
	return x->place - y->place;
}

/* places every item and writes (or plans) the atlases; leaves the item table in o->items */
static bool pack_atlases(Out *op, GameData *gd, bool (*progress)(int done, int total))
{
	int n = gd->nitems;
	/* owner group of every item: sprites, then tilesets, then fonts, then the
	 * rest by their page */
	int *group = malloc(n * sizeof(int));
	for (int i = 0; i < n; i++)
		group[i] = -1;
	int g = 0;
	for (int s = 0; s < gd->nsprites; s++, g++)
		for (int f = 0; f < gd->sprites[s].nframes; f++) {
			int it = gd->sprites[s].frames[f];
			if (it >= 0 && it < n && group[it] < 0)
				group[it] = g;
		}
	for (int t = 0; t < gd->ntilesets; t++, g++) {
		int it = gd->tilesets[t].item;
		if (it >= 0 && it < n && group[it] < 0)
			group[it] = g;
	}
	for (int f = 0; f < gd->nfonts; f++, g++) {
		int it = gd->fonts[f].item;
		if (it >= 0 && it < n && group[it] < 0)
			group[it] = g;
	}
	for (int i = 0; i < n; i++)
		if (group[i] < 0)
			group[i] = g + gd->items[i].tex;
	int ngroups = g + gd->npages;

	/* identical source rectangles share one place */
	Key *keys = malloc(n * sizeof(Key));
	for (int i = 0; i < n; i++) {
		TexItem *t = &gd->items[i];
		keys[i] = (Key){ t->tex, t->sx, t->sy, t->sw, t->sh, i };
	}
	qsort(keys, n, sizeof(Key), cmp_key);
	int *place_of = malloc(n * sizeof(int));
	Place *places = calloc(n, sizeof(Place));
	int nplaces = 0;
	for (int i = 0; i < n; i++) {
		Key *k = &keys[i];
		const Key *q = i > 0 ? &keys[i - 1] : NULL;
		if (q && q->page == k->page && q->sy == k->sy && q->sx == k->sx && q->sw == k->sw && q->sh == k->sh) {
			place_of[k->place] = place_of[keys[i - 1].place];
			continue;
		}
		TexItem *t = &gd->items[k->place];
		places[nplaces] = (Place){ k->place, t->sw, t->sh, -1, 0, 0, 1 };
		place_of[k->place] = nplaces++;
	}
	free(keys);

	/* places per group (a shared place goes with its first group) */
	int *pgroup = malloc(nplaces * sizeof(int));
	for (int p = 0; p < nplaces; p++)
		pgroup[p] = -1;
	for (int i = 0; i < n; i++) {
		int p = place_of[i];
		if (pgroup[p] < 0 || group[i] < pgroup[p])
			pgroup[p] = group[i];
	}
	int *count = calloc(ngroups + 1, sizeof(int));
	for (int p = 0; p < nplaces; p++)
		if (places[p].w > 0 && places[p].h > 0 && places[p].item >= 0 && gd->items[places[p].item].tex >= 0 &&
		    gd->items[places[p].item].tex < gd->npages)
			count[pgroup[p] + 1]++;
	for (int k = 0; k < ngroups; k++)
		count[k + 1] += count[k];
	Place **order = malloc((nplaces ? nplaces : 1) * sizeof(Place *));
	int *fill = calloc(ngroups, sizeof(int));
	for (int p = 0; p < nplaces; p++)
		if (places[p].w > 0 && places[p].h > 0 && gd->items[places[p].item].tex >= 0 &&
		    gd->items[places[p].item].tex < gd->npages)
			order[count[pgroup[p]] + fill[pgroup[p]]++] = &places[p];

	/* groups in order of their first page, so the page cache stays warm */
	int *gorder = malloc(ngroups * sizeof(int));
	int *gpage = malloc(ngroups * sizeof(int));
	for (int k = 0; k < ngroups; k++) {
		gorder[k] = k;
		gpage[k] = fill[k] ? gd->items[order[count[k]]->item].tex : 1 << 30;
	}
	for (int a = 1; a < ngroups; a++) {     /* insertion sort by page, stable */
		int v = gorder[a], j = a - 1;
		while (j >= 0 && gpage[gorder[j]] > gpage[v]) {
			gorder[j + 1] = gorder[j];
			j--;
		}
		gorder[j + 1] = v;
	}
	bool go = true;
	for (int k = 0; k < ngroups && go; k++) {
		int gi = gorder[k];
		if (fill[gi])
			pack_group(op, gd, &order[count[gi]], fill[gi], gi);
		if (progress && (k % 64 == 0 || k == ngroups - 1))
			go = progress(k + 1, ngroups);
	}

	uint8_t *items = calloc(n, ITEM_REC);
	for (int i = 0; i < n; i++) {
		Place *p = &places[place_of[i]];
		put32(items + i * ITEM_REC, p->atlas < 0 ? 0xffffffffu : (uint32_t)p->atlas);
		put16(items + i * ITEM_REC + 4, p->x);
		put16(items + i * ITEM_REC + 6, p->y);
	}
	op->items = items;
	op->nplaces = nplaces;
	free(gorder);
	free(gpage);
	free(order);
	free(fill);
	free(count);
	free(pgroup);
	free(places);
	free(place_of);
	free(group);
	return go;
}

extern bool g_quiet;   /* data.c */

bool pack_write(GameData *gd, const char *path, bool (*progress)(int done, int total))
{
	int n = gd->nitems;
	Out o = { 0 };
	o.f = fopen(path, "wb");
	if (!o.f) {
		fprintf(stderr, "cannot write %s\n", path);
		return false;
	}
	uint8_t hdr[32] = { 0 };
	fwrite(hdr, 1, sizeof hdr, o.f);
	o.pos = sizeof hdr;
	if (!pack_atlases(&o, gd, progress)) {
		fclose(o.f);
		return false;
	}

	/* item table and atlas table */
	uint32_t items_off = o.pos;
	fwrite(o.items, ITEM_REC, n, o.f);
	o.pos += n * ITEM_REC;
	uint32_t atlas_off = o.pos;
	fwrite(o.recs, ATLAS_REC, o.natlas, o.f);

	memcpy(hdr, "PTPK", 4);
	put32(hdr + 4, PACK_VERSION);
	put32(hdr + 8, n);
	put32(hdr + 12, o.natlas);
	put32(hdr + 16, items_off);
	put32(hdr + 20, atlas_off);
	put32(hdr + 24, (uint32_t)gd->size);
	put32(hdr + 28, tpag_check(gd));
	fseek(o.f, 0, SEEK_SET);
	fwrite(hdr, 1, sizeof hdr, o.f);
	bool ok = !ferror(o.f);
	ok = fclose(o.f) == 0 && ok;

	if (!g_quiet)
		printf("%d atlases (%d paletted, %d RGBA) for %d items in %d places; %.0f MB written (%.0f MB as RGBA)\n",
	       o.natlas, o.n_p8, o.n_rgba, n, o.nplaces, o.written_bytes / 1048576.0, o.raw_bytes / 1048576.0);
	for (int i = 0; i < PAGE_CACHE; i++) {
		free(cache[i].px);
		cache[i].px = NULL;
	}
	free(o.items);
	free(o.recs);
	return ok;
}

/* ================================================================ reader */

static FILE *pack_file;
#ifdef PT_VITA
/* atlas reads go straight to sceIo: newlib's fseek+fread was slow enough to stall room
 * changes on the console */
static SceUID pack_fd = -1;
#endif

bool pack_open(GameData *gd, const char *path, uint32_t datawin_size)
{
	FILE *f = fopen(path, "rb");
	if (!f)
		return false;
	uint8_t hdr[32];
	if (fread(hdr, 1, 32, f) != 32 || memcmp(hdr, "PTPK", 4) != 0 || get32(hdr + 4) < 1 ||
	    get32(hdr + 4) > PACK_VERSION) {
		fprintf(stderr, "%s is not a texture pack of this version; run ptconvert again\n", path);
		fclose(f);
		return false;
	}
	uint32_t n = get32(hdr + 8), natlas = get32(hdr + 12);
	if (n != (uint32_t)gd->nitems || get32(hdr + 24) != datawin_size || get32(hdr + 28) != tpag_check(gd)) {
		fprintf(stderr, "%s was made from a different data.win; run ptconvert again\n", path);
		fclose(f);
		return false;
	}
	uint8_t *items = malloc((size_t)n * ITEM_REC), *atl = malloc((size_t)natlas * ATLAS_REC + 1);
	fseek(f, get32(hdr + 16), SEEK_SET);
	bool ok = fread(items, ITEM_REC, n, f) == n;
	fseek(f, get32(hdr + 20), SEEK_SET);
	ok = ok && fread(atl, ATLAS_REC, natlas, f) == natlas;
	if (!ok) {
		fprintf(stderr, "%s is cut short; copy it again\n", path);
		free(items);
		free(atl);
		fclose(f);
		return false;
	}
	for (uint32_t i = 0; i < n; i++) {
		TexItem *t = &gd->items[i];
		uint32_t a = get32(items + i * ITEM_REC);
		t->tex = a == 0xffffffffu ? -1 : (int)a;
		t->sx = get16(items + i * ITEM_REC + 4);
		t->sy = get16(items + i * ITEM_REC + 6);
	}
	free(gd->pages);
	gd->npages = natlas;
	gd->pages = calloc(natlas ? natlas : 1, sizeof(TexPage));
	for (uint32_t i = 0; i < natlas; i++) {
		const uint8_t *r = atl + i * ATLAS_REC;
		TexPage *pg = &gd->pages[i];
		pg->w = get16(r);
		pg->h = get16(r + 2);
		pg->format = r[4];
		pg->codec = r[5];
		pg->blob = get32(r + 8);
		pg->len = get32(r + 12);
	}
	free(items);
	free(atl);
	pack_file = f;
#ifdef PT_VITA
	pack_fd = sceIoOpen(path, SCE_O_RDONLY, 0);
#endif
	gd->packed = true;
	return true;
}

/* reads atlas i: RGBA8 pixels (format 0) or a 1024 byte palette followed by
 * indices (format 1); the caller frees the buffer */
static uint8_t *pack_read_stored(GameData *gd, int i);

uint8_t *pack_read(GameData *gd, int i)
{
	uint8_t *buf = pack_read_stored(gd, i);
	if (!buf || gd->pages[i].codec != 1)
		return buf;
	TexPage *pg = &gd->pages[i];
	size_t raw_len = pg->format == 1 ? 1024 + (size_t)pg->w * pg->h : (size_t)pg->w * pg->h * 4;
	uint8_t *raw = malloc(raw_len);
	if (!raw)
		fprintf(stderr, "[tex] atlas %d: out of memory (%u KB to unpack)\n", i, (unsigned)(raw_len / 1024));
	if (!raw || !lz4_decompress(buf, pg->len, raw, raw_len)) {
		if (raw)
			fprintf(stderr, "[tex] atlas %d: compressed data is damaged\n", i);
		free(raw);
		raw = NULL;
	}
	free(buf);
	return raw;
}

static uint8_t *pack_read_stored(GameData *gd, int i)
{
	if (!pack_file || i < 0 || i >= gd->npages)
		return NULL;
	TexPage *pg = &gd->pages[i];
	uint8_t *buf = malloc(pg->len ? pg->len : 1);
	if (!buf) {
		fprintf(stderr, "[tex] atlas %d: out of memory (%u KB to read)\n", i, (unsigned)(pg->len / 1024));
		return NULL;
	}
#ifdef PT_VITA
	if (pack_fd >= 0) {
		/* sceIoPread carries its own offset: the background loader (draw.c) reads beside
		 * the main thread */
		uint32_t got = 0;
		while (got < pg->len) {
			int r = sceIoPread(pack_fd, buf + got, pg->len - got, (SceOff)pg->blob + got);
			if (r <= 0)
				break;
			got += (uint32_t)r;
		}
		if (got == pg->len)
			return buf;
		fprintf(stderr, "[tex] atlas %d: read failed\n", i);
		free(buf);
		return NULL;
	}
#endif
	if (fseek(pack_file, pg->blob, SEEK_SET) != 0 || fread(buf, 1, pg->len, pack_file) != pg->len) {
		fprintf(stderr, "[tex] atlas %d: read failed\n", i);
		free(buf);
		return NULL;
	}
	return buf;
}
