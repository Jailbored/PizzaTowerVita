/* TrueType reader and rasterizer for font_add (see ttf.h).
 *
 * The Chinese, Japanese and Korean fonts are 6-10 MB each and a language uses three, so the
 * files stay on the card: only the small tables are kept in memory, and the outlines of the
 * characters that are needed. */
#include "ttf.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct Ttf {
	FILE *f;
	int upm, ascent, descent, gap, nglyphs, nhm, loca_long;
	uint8_t *cmap, *hmtx, *loca;
	uint32_t cmap_len, hmtx_len, loca_len, glyf, glyf_len;
	const uint8_t *sub;   /* the character table used, in cmap */
	uint8_t **outline;    /* per glyph, NULL = not read */
};

static int u16(const uint8_t *p) { return p[0] << 8 | p[1]; }
static int s16(const uint8_t *p) { return (int16_t)(p[0] << 8 | p[1]); }
static uint32_t u32(const uint8_t *p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }

static bool read_at(Ttf *t, uint32_t off, void *out, uint32_t n)
{
	return fseek(t->f, (long)off, SEEK_SET) == 0 && fread(out, 1, n, t->f) == n;
}

static uint8_t *load(Ttf *t, const uint8_t *dir, int n, const char *tag, uint32_t *len)
{
	for (int i = 0; i < n; i++)
		if (!memcmp(dir + i * 16, tag, 4)) {
			uint32_t off = u32(dir + i * 16 + 8), l = u32(dir + i * 16 + 12);
			if (l > (4u << 20))
				return NULL;
			uint8_t *d = calloc(1, l + 4);
			if (d && !read_at(t, off, d, l)) {
				free(d);
				d = NULL;
			}
			*len = l;
			return d;
		}
	return NULL;
}

void ttf_close(Ttf *t)
{
	if (!t)
		return;
	if (t->f)
		fclose(t->f);
	for (int i = 0; t->outline && i < t->nglyphs; i++)
		free(t->outline[i]);
	free(t->outline);
	free(t->cmap);
	free(t->hmtx);
	free(t->loca);
	free(t);
}

Ttf *ttf_open(const char *path)
{
	Ttf *t = calloc(1, sizeof *t);
	if (!t)
		return NULL;
	uint8_t hd[12], *dir = NULL, *head = NULL, *hhea = NULL, *maxp = NULL;
	uint32_t l1 = 0, l2 = 0, l3 = 0;
	bool ok = false;
	t->f = fopen(path, "rb");
	if (!t->f || fread(hd, 1, 12, t->f) != 12)
		goto out;
	int n = u16(hd + 4);
	dir = malloc(n * 16 + 1);
	if (!dir || fread(dir, 16, n, t->f) != (size_t)n)
		goto out;
	head = load(t, dir, n, "head", &l1);
	hhea = load(t, dir, n, "hhea", &l2);
	maxp = load(t, dir, n, "maxp", &l3);
	t->cmap = load(t, dir, n, "cmap", &t->cmap_len);
	t->hmtx = load(t, dir, n, "hmtx", &t->hmtx_len);
	t->loca = load(t, dir, n, "loca", &t->loca_len);
	for (int i = 0; i < n; i++)
		if (!memcmp(dir + i * 16, "glyf", 4)) {
			t->glyf = u32(dir + i * 16 + 8);
			t->glyf_len = u32(dir + i * 16 + 12);
		}
	if (!head || !hhea || !maxp || !t->cmap || !t->hmtx || !t->loca || !t->glyf || l1 < 54 || l2 < 36 || l3 < 6 || t->cmap_len < 4)
		goto out;
	t->upm = u16(head + 18);
	t->loca_long = s16(head + 50) != 0;
	t->ascent = s16(hhea + 4);
	t->descent = s16(hhea + 6);
	t->gap = s16(hhea + 8);
	t->nhm = u16(hhea + 34);
	t->nglyphs = u16(maxp + 4);
	if (!t->upm || !t->nhm || (uint32_t)t->nhm * 4 > t->hmtx_len || (uint32_t)(t->nglyphs + 1) * (t->loca_long ? 4 : 2) > t->loca_len)
		goto out;
	int best = 0;
	for (int i = 0, k = u16(t->cmap + 2); i < k && 12u + i * 8 <= t->cmap_len; i++) {
		uint32_t off = u32(t->cmap + 4 + i * 8 + 4);
		if (off + 16 > t->cmap_len)
			continue;
		int fmt = u16(t->cmap + off), rank = fmt == 12 ? 2 : fmt == 4 ? 1 : 0;
		if (rank > best) {
			best = rank;
			t->sub = t->cmap + off;
		}
	}
	t->outline = calloc(t->nglyphs + 1, sizeof *t->outline);
	ok = best && t->outline;
out:
	free(dir);
	free(head);
	free(hhea);
	free(maxp);
	if (!ok) {
		ttf_close(t);
		return NULL;
	}
	return t;
}

int ttf_glyph(Ttf *t, int ch)
{
	const uint8_t *s = t->sub, *end = t->cmap + t->cmap_len;
	int g = 0;
	if (u16(s) == 12) {
		uint32_t lo = 0, hi = u32(s + 12);
		if (hi > (uint32_t)(end - s - 16) / 12)
			hi = (uint32_t)(end - s - 16) / 12;
		while (lo < hi) {
			uint32_t m = (lo + hi) / 2;
			const uint8_t *e = s + 16 + m * 12;
			if ((uint32_t)ch < u32(e)) hi = m;
			else if ((uint32_t)ch > u32(e + 4)) lo = m + 1;
			else { g = (int)(u32(e + 8) + (uint32_t)ch - u32(e)); break; }
		}
	} else if (ch < 0x10000) {
		int n2 = u16(s + 6);
		for (int i = 0; i < n2 && s + 16 + n2 * 3 + i <= end - 2; i += 2) {
			if (ch > u16(s + 14 + i))
				continue;
			const uint8_t *st = s + 16 + n2 + i, *de = st + n2, *ro = de + n2;
			if (ch < u16(st))
				break;
			if (!u16(ro)) {
				g = (ch + u16(de)) & 0xffff;
			} else {
				const uint8_t *p = ro + u16(ro) + (ch - u16(st)) * 2;
				if (p + 2 <= end && u16(p))
					g = (u16(p) + u16(de)) & 0xffff;
			}
			break;
		}
	}
	return g > 0 && g < t->nglyphs ? g : 0;
}

void ttf_metrics(Ttf *t, int *upm, int *ascent, int *descent, int *gap)
{
	*upm = t->upm;
	*ascent = t->ascent;
	*descent = t->descent;
	*gap = t->gap;
}

int ttf_advance(Ttf *t, int g)
{
	return u16(t->hmtx + (g < t->nhm ? g : t->nhm - 1) * 4);
}

static uint32_t glyph_at(Ttf *t, int g, uint32_t *len)
{
	uint32_t a = t->loca_long ? u32(t->loca + g * 4) : u16(t->loca + g * 2) * 2u;
	uint32_t b = t->loca_long ? u32(t->loca + g * 4 + 4) : u16(t->loca + g * 2 + 2) * 2u;
	*len = b > a && b <= t->glyf_len && b - a < (1u << 20) ? b - a : 0;
	return a;
}

/* kept outlines: u32 length, then the data */
static uint8_t *keep(const uint8_t *d, uint32_t n)
{
	uint8_t *p = malloc(n + 4);
	if (p) {
		memcpy(p, &n, 4);
		if (d)
			memcpy(p + 4, d, n);
	}
	return p;
}

static const uint8_t *outline(Ttf *t, int g, uint32_t *len)
{
	if (g < 0 || g >= t->nglyphs)
		return NULL;
	if (!t->outline[g]) {
		uint32_t n, off = glyph_at(t, g, &n);
		uint8_t *p = keep(NULL, n);
		if (p && n && !read_at(t, t->glyf + off, p + 4, n))
			memset(p, 0, 4);
		t->outline[g] = p;
	}
	if (!t->outline[g])
		return NULL;
	memcpy(len, t->outline[g], 4);
	return t->outline[g] + 4;
}

static Ttf *sort_t;
static int by_offset(const void *a, const void *b)
{
	uint32_t l, x = glyph_at(sort_t, *(const int *)a, &l), y = glyph_at(sort_t, *(const int *)b, &l);
	return x < y ? -1 : x > y;
}

void ttf_want(Ttf *t, const int *chars, int n)
{
	enum { CHUNK = 256 << 10 };
	int *g = malloc((n + 1) * sizeof *g), k = 0;
	uint8_t *buf = malloc(CHUNK);
	if (g && buf) {
		for (int i = 0; i < n; i++) {
			int x = ttf_glyph(t, chars[i]);
			if (x && !t->outline[x])
				g[k++] = x;
		}
		sort_t = t;
		qsort(g, k, sizeof *g, by_offset);
		uint32_t at = 0, have = 0;   /* the part of the glyf table in buf */
		for (int i = 0; i < k; i++) {
			uint32_t len, off = glyph_at(t, g[i], &len);
			if (t->outline[g[i]])
				continue;
			if (len > CHUNK)
				continue;
			if (off < at || off + len > at + have) {
				at = off;
				have = t->glyf_len - off < CHUNK ? t->glyf_len - off : CHUNK;
				if (!read_at(t, t->glyf + at, buf, have)) {
					have = 0;
					break;
				}
			}
			t->outline[g[i]] = keep(buf + (off - at), len);
		}
	}
	free(buf);
	free(g);
}

/* ---- outlines to lines */
typedef struct { float x0, y0, x1, y1; } Seg;
typedef struct { Seg *s; int n, cap; } Segs;

static void seg(Segs *S, float x0, float y0, float x1, float y1)
{
	if (S->n == S->cap) {
		int c = S->cap ? S->cap * 2 : 256;
		Seg *p = realloc(S->s, c * sizeof *p);
		if (!p)
			return;
		S->s = p;
		S->cap = c;
	}
	S->s[S->n++] = (Seg){ x0, y0, x1, y1 };
}

static void curve(Segs *S, float x0, float y0, float cx, float cy, float x1, float y1)
{
	float dx = x0 - 2 * cx + x1, dy = y0 - 2 * cy + y1;
	int n = 1 + (int)sqrtf(sqrtf(dx * dx + dy * dy) * 2.5f);   /* within about 0.1 pixel */
	if (n > 16)
		n = 16;
	float px = x0, py = y0;
	for (int i = 1; i <= n; i++) {
		float u = (float)i / n, v = 1 - u;
		float x = v * v * x0 + 2 * u * v * cx + u * u * x1, y = v * v * y0 + 2 * u * v * cy + u * u * y1;
		seg(S, px, py, x, y);
		px = x;
		py = y;
	}
}

/* m: x' = m0 x + m2 y + m4, y' = m1 x + m3 y + m5 (pixels, y down) */
static void trace(Ttf *t, int g, const float *m, Segs *S, int depth)
{
	uint32_t len;
	const uint8_t *d = outline(t, g, &len), *end = d + len;
	if (!d || len < 10 || depth > 5)
		return;
	int nc = s16(d);
	const uint8_t *p = d + 10;
	if (nc < 0) {
		int flags;
		do {
			if (p + 4 > end)
				return;
			flags = u16(p);
			int sub = u16(p + 2);
			p += 4;
			if (p + (flags & 1 ? 4 : 2) + (flags & 0x80 ? 8 : flags & 0x40 ? 4 : flags & 8 ? 2 : 0) > end)
				return;
			float dx = 0, dy = 0, a = 1, b = 0, c = 0, e = 1;
			if (flags & 1) { if (flags & 2) { dx = (float)s16(p); dy = (float)s16(p + 2); } p += 4; }
			else { if (flags & 2) { dx = (int8_t)p[0]; dy = (int8_t)p[1]; } p += 2; }
			if (flags & 8) { a = e = s16(p) / 16384.0f; p += 2; }
			else if (flags & 0x40) { a = s16(p) / 16384.0f; e = s16(p + 2) / 16384.0f; p += 4; }
			else if (flags & 0x80) {
				a = s16(p) / 16384.0f; b = s16(p + 2) / 16384.0f;
				c = s16(p + 4) / 16384.0f; e = s16(p + 6) / 16384.0f;
				p += 8;
			}
			float k[6] = { m[0] * a + m[2] * b, m[1] * a + m[3] * b, m[0] * c + m[2] * e, m[1] * c + m[3] * e,
			               m[0] * dx + m[2] * dy + m[4], m[1] * dx + m[3] * dy + m[5] };
			trace(t, sub, k, S, depth + 1);
		} while (flags & 0x20);
		return;
	}
	if (!nc || p + nc * 2 + 2 > end)
		return;
	const uint8_t *ends = p;
	int np = u16(p + (nc - 1) * 2) + 1;
	p += nc * 2;
	p += 2 + u16(p);
	uint8_t *fl = malloc(np);
	float *xy = malloc(np * 2 * sizeof *xy);
	if (!fl || !xy)
		goto out;
	for (int i = 0; i < np;) {
		if (p >= end)
			goto out;
		uint8_t f = *p++;
		int rep = 1;
		if (f & 8) {
			if (p >= end)
				goto out;
			rep += *p++;
		}
		while (rep-- && i < np)
			fl[i++] = f;
	}
	for (int axis = 0; axis < 2; axis++) {
		int v = 0, sh = axis ? 4 : 2, same = axis ? 32 : 16;
		for (int i = 0; i < np; i++) {
			if (fl[i] & sh) {
				if (p >= end)
					goto out;
				v += fl[i] & same ? *p : -(int)*p;
				p++;
			} else if (!(fl[i] & same)) {
				if (p + 2 > end)
					goto out;
				v += s16(p);
				p += 2;
			}
			xy[i * 2 + axis] = (float)v;
		}
	}
	for (int i = 0; i < np; i++) {
		float x = xy[i * 2], y = xy[i * 2 + 1];
		xy[i * 2] = m[0] * x + m[2] * y + m[4];
		xy[i * 2 + 1] = m[1] * x + m[3] * y + m[5];
	}
	int first = 0;
	for (int c = 0; c < nc; c++) {
		int last = u16(ends + c * 2), n = last - first + 1;
		if (last >= np || n < 2) {
			first = last + 1;
			continue;
		}
		#define PX(i) xy[(first + (i) % n) * 2]
		#define PY(i) xy[(first + (i) % n) * 2 + 1]
		#define ON(i) (fl[first + (i) % n] & 1)
		int s = 0;
		while (s < n && !ON(s))
			s++;
		float sx, sy, x, y;
		if (s < n) {
			sx = PX(s);
			sy = PY(s);
		} else {   /* only control points: start halfway between two */
			s = 0;
			sx = (PX(0) + PX(n - 1)) / 2;
			sy = (PY(0) + PY(n - 1)) / 2;
			s = n - 1;
		}
		x = sx;
		y = sy;
		for (int i = 1; i <= n; i++) {
			if (ON(s + i)) {
				seg(S, x, y, PX(s + i), PY(s + i));
				x = PX(s + i);
				y = PY(s + i);
				continue;
			}
			float cx = PX(s + i), cy = PY(s + i), ex, ey;
			if (i == n) {
				ex = sx;
				ey = sy;
			} else if (ON(s + i + 1)) {
				ex = PX(s + i + 1);
				ey = PY(s + i + 1);
				i++;
			} else {
				ex = (cx + PX(s + i + 1)) / 2;
				ey = (cy + PY(s + i + 1)) / 2;
			}
			curve(S, x, y, cx, cy, ex, ey);
			x = ex;
			y = ey;
		}
		if (x != sx || y != sy)
			seg(S, x, y, sx, sy);
		first = last + 1;
	}
out:
	free(fl);
	free(xy);
}

/* adds a line to the accumulation buffer: each cell gets the change in covered area from its
 * left neighbour, so a running sum along the row gives the coverage */
static void add_line(float *acc, int w, int h, float x0, float y0, float x1, float y1)
{
	if (y0 == y1)
		return;
	float dir = 1;
	if (y0 > y1) {
		float k = y0; y0 = y1; y1 = k;
		k = x0; x0 = x1; x1 = k;
		dir = -1;
	}
	float dxdy = (x1 - x0) / (y1 - y0), x = x0;
	if (y0 < 0) {
		x -= y0 * dxdy;
		y0 = 0;
	}
	for (int y = (int)y0; y < h && y < y1; y++) {
		float *row = acc + (size_t)y * (w + 2);
		float dy = fminf((float)(y + 1), y1) - fmaxf((float)y, y0);
		float xn = x + dxdy * dy, d = dy * dir;
		float a = fminf(x, xn), b = fmaxf(x, xn);
		a = fmaxf(0, fminf(a, (float)w));
		b = fmaxf(0, fminf(b, (float)w));
		float af = floorf(a), bc = ceilf(b);
		int ai = (int)af, bi = (int)bc;
		if (bi <= ai + 1) {
			float mid = (a + b) / 2 - af;
			row[ai] += d * (1 - mid);
			row[ai + 1] += d * mid;
		} else {
			float s = 1 / (b - a), a0 = 1 - (a - af), first = 0.5f * s * a0 * a0;
			float bf = b - bc + 1, last = 0.5f * s * bf * bf;
			row[ai] += d * first;
			if (bi == ai + 2) {
				row[ai + 1] += d * (1 - first - last);
			} else {
				float second = s * (1.5f - (a - af));
				row[ai + 1] += d * (second - first);
				for (int i = ai + 2; i < bi - 1; i++)
					row[i] += d * s;
				row[bi - 1] += d * (1 - (second + (float)(bi - ai - 3) * s) - last);
			}
			row[bi] += d * last;
		}
		x = xn;
	}
}

uint8_t *ttf_render(Ttf *t, int g, float scale, int *ox, int *oy, int *ow, int *oh)
{
	Segs S = { 0 };
	const float m[6] = { scale, 0, 0, -scale, 0, 0 };
	trace(t, g, m, &S, 0);
	uint8_t *out = NULL;
	*ow = *oh = *ox = *oy = 0;
	if (!S.n)
		goto done;
	float l = 1e9f, r = -1e9f, u = 1e9f, b = -1e9f;
	for (int i = 0; i < S.n; i++) {
		l = fminf(l, fminf(S.s[i].x0, S.s[i].x1));
		r = fmaxf(r, fmaxf(S.s[i].x0, S.s[i].x1));
		u = fminf(u, fminf(S.s[i].y0, S.s[i].y1));
		b = fmaxf(b, fmaxf(S.s[i].y0, S.s[i].y1));
	}
	if (!(l > -4096 && r < 4096 && u > -4096 && b < 4096))
		goto done;
	int x = (int)floorf(l), y = (int)floorf(u), w = (int)ceilf(r) - x, h = (int)ceilf(b) - y;
	if (w <= 0 || h <= 0 || w > 512 || h > 512)
		goto done;
	float *acc = calloc((size_t)(w + 2) * h, sizeof *acc);
	out = malloc((size_t)w * h);
	if (acc && out) {
		for (int i = 0; i < S.n; i++)
			add_line(acc, w, h, S.s[i].x0 - x, S.s[i].y0 - y, S.s[i].x1 - x, S.s[i].y1 - y);
		for (int j = 0; j < h; j++) {
			float sum = 0;
			for (int i = 0; i < w; i++) {
				sum += acc[(size_t)j * (w + 2) + i];
				float c = fabsf(sum);
				out[(size_t)j * w + i] = c >= 1 ? 255 : (uint8_t)(c * 255 + 0.5f);
			}
		}
		*ox = x;
		*oy = y;
		*ow = w;
		*oh = h;
	} else {
		free(out);
		out = NULL;
	}
	free(acc);
done:
	free(S.s);
	return out;
}
