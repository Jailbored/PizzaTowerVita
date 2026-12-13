/* PNG reader that hands out one row at a time, for the translated pictures in lang/graphics.
 * They are up to 2048x2048: decoded as a whole one takes 16 MB (twice that with a common
 * decoder's own buffers), too much for the Vita next to the game. Here only the compressed
 * file, a 32 KB window and two rows are in memory. 8 bits per channel, not interlaced. */
#include "png.h"

#include <stdlib.h>
#include <string.h>

typedef struct {
	uint16_t count[16], symbol[288];
	uint16_t fast[1024];   /* symbol << 4 | length for codes of up to 10 bits, 0 = longer */
} Huff;

typedef struct {
	const uint8_t *in, *end;
	uint64_t bits;
	int nbits;
	bool bad, done;
	uint8_t win[32768];
	uint32_t wp;
	/* rows */
	int w, h, channels, color, y;
	size_t rowlen, rp;     /* with the filter byte */
	uint8_t *row, *prev, *rgba;
	const uint8_t *plte, *trns;
	uint32_t nplte, ntrns;
	PngRow cb;
	void *user;
} Png;

static inline void fill(Png *p)
{
	while (p->nbits <= 56) {
		if (p->in < p->end)
			p->bits |= (uint64_t)*p->in++ << p->nbits;
		else if (p->nbits <= 0)
			p->bad = true;
		p->nbits += 8;
	}
}

static inline uint32_t get(Png *p, int n)
{
	if (p->nbits < n)
		fill(p);
	uint32_t v = (uint32_t)(p->bits & ((1ull << n) - 1));
	p->bits >>= n;
	p->nbits -= n;
	return v;
}

static bool huff_make(Huff *h, const uint8_t *len, int n)
{
	uint16_t offs[16], next[16];
	memset(h, 0, sizeof *h);
	for (int i = 0; i < n; i++)
		h->count[len[i]]++;
	h->count[0] = 0;
	int left = 1;
	for (int i = 1; i < 16; i++) {
		left = left * 2 - h->count[i];
		if (left < 0)
			return false;
	}
	offs[1] = 0;
	next[0] = next[1] = 0;
	int code = 0;
	for (int i = 1; i < 16; i++) {
		next[i] = (uint16_t)code;
		code = (code + h->count[i]) << 1;
		if (i < 15)
			offs[i + 1] = offs[i] + h->count[i];
	}
	for (int i = 0; i < n; i++) {
		int l = len[i];
		if (!l)
			continue;
		h->symbol[offs[l]++] = (uint16_t)i;
		int c = next[l]++;
		if (l <= 10) {
			int r = 0;
			for (int b = 0; b < l; b++)
				r |= ((c >> b) & 1) << (l - 1 - b);
			for (; r < 1024; r += 1 << l)
				h->fast[r] = (uint16_t)(i << 4 | l);
		}
	}
	return true;
}

static inline int sym(Png *p, const Huff *h)
{
	if (p->nbits < 15)
		fill(p);
	uint32_t f = h->fast[p->bits & 1023];
	if (f) {
		p->bits >>= f & 15;
		p->nbits -= f & 15;
		return (int)(f >> 4);
	}
	int code = 0, first = 0, index = 0;
	for (int l = 1; l < 16; l++) {
		code |= (int)(p->bits & 1);
		p->bits >>= 1;
		p->nbits--;
		int c = h->count[l];
		if (code - c < first)
			return h->symbol[index + (code - first)];
		index += c;
		first = (first + c) << 1;
		code <<= 1;
	}
	p->bad = true;
	return 256;
}

static void row_done(Png *p)
{
	uint8_t *r = p->row + 1, *u = p->prev + 1;
	size_t n = p->rowlen - 1;
	int bpp = p->channels;
	p->rp = 0;
	switch (p->row[0]) {
	case 0: break;
	case 1:
		for (size_t i = bpp; i < n; i++) r[i] += r[i - bpp];
		break;
	case 2:
		for (size_t i = 0; i < n; i++) r[i] += u[i];
		break;
	case 3:
		for (size_t i = 0; i < n; i++) r[i] += (uint8_t)(((i >= (size_t)bpp ? r[i - bpp] : 0) + u[i]) >> 1);
		break;
	case 4:
		for (size_t i = 0; i < n; i++) {
			int a = i >= (size_t)bpp ? r[i - bpp] : 0, b = u[i], c = i >= (size_t)bpp ? u[i - bpp] : 0;
			int pa = abs(b - c), pb = abs(a - c), pc = abs(a + b - 2 * c);
			r[i] += (uint8_t)(pa <= pb && pa <= pc ? a : pb <= pc ? b : c);
		}
		break;
	default: p->bad = true; return;
	}
	const uint8_t *out = r;
	if (p->color != 6) {
		uint8_t *o = p->rgba;
		for (int x = 0; x < p->w; x++, o += 4) {
			const uint8_t *s = r + (size_t)x * bpp;
			o[3] = 255;
			if (p->color == 2) {
				o[0] = s[0]; o[1] = s[1]; o[2] = s[2];
			} else if (p->color == 3) {
				uint32_t k = s[0];
				if (k * 3 + 2 < p->nplte)
					memcpy(o, p->plte + k * 3, 3);
				else
					o[0] = o[1] = o[2] = 0;
				if (k < p->ntrns)
					o[3] = p->trns[k];
			} else {
				o[0] = o[1] = o[2] = s[0];
				if (p->color == 4)
					o[3] = s[1];
			}
		}
		out = p->rgba;
	}
	p->cb(p->user, p->y, out);
	uint8_t *t = p->prev;
	p->prev = p->row;
	p->row = t;
	if (++p->y == p->h)
		p->done = true;
}

static inline void put(Png *p, uint8_t b)
{
	p->win[p->wp++ & 32767] = b;
	if (p->done || p->bad)
		return;
	p->row[p->rp++] = b;
	if (p->rp == p->rowlen)
		row_done(p);
}

static void inflate_png(Png *p)
{
	static const uint16_t lbase[] = { 3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,43,51,59,67,83,99,115,131,163,195,227,258 };
	static const uint8_t lext[] = { 0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,0 };
	static const uint16_t dbase[] = { 1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,257,385,513,769,1025,1537,2049,3073,4097,6145,8193,12289,16385,24577 };
	static const uint8_t dext[] = { 0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,8,8,9,9,10,10,11,11,12,12,13,13 };
	static const uint8_t order[19] = { 16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15 };
	Huff *lit = malloc(2 * sizeof(Huff)), *dist = lit + 1;
	if (!lit) {
		p->bad = true;
		return;
	}
	get(p, 16);   /* zlib header */
	for (bool last = false; !last && !p->bad && !p->done;) {
		last = get(p, 1);
		int type = (int)get(p, 2);
		if (type == 0) {
			get(p, p->nbits & 7);
			uint32_t n = get(p, 16);
			get(p, 16);
			while (n-- && !p->bad && !p->done)
				put(p, (uint8_t)get(p, 8));
			continue;
		}
		uint8_t len[320];
		if (type == 1) {
			memset(len, 8, 144);
			memset(len + 144, 9, 112);
			memset(len + 256, 7, 24);
			memset(len + 280, 8, 8);
			huff_make(lit, len, 288);
			memset(len, 5, 30);
			huff_make(dist, len, 30);
		} else if (type == 2) {
			int nl = (int)get(p, 5) + 257, nd = (int)get(p, 5) + 1, nc = (int)get(p, 4) + 4;
			memset(len, 0, sizeof len);
			for (int i = 0; i < nc; i++)
				len[order[i]] = (uint8_t)get(p, 3);
			if (nl > 286 || nd > 30 || !huff_make(lit, len, 19)) {
				p->bad = true;
				break;
			}
			for (int i = 0; i < nl + nd && !p->bad;) {
				int s = sym(p, lit);
				if (s < 16) {
					len[i++] = (uint8_t)s;
					continue;
				}
				int v = 0, rep;
				if (s == 16) {
					if (!i) { p->bad = true; break; }
					v = len[i - 1];
					rep = 3 + (int)get(p, 2);
				} else {
					rep = s == 17 ? 3 + (int)get(p, 3) : 11 + (int)get(p, 7);
				}
				if (i + rep > nl + nd) { p->bad = true; break; }
				while (rep--)
					len[i++] = (uint8_t)v;
			}
			if (p->bad || !huff_make(dist, len + nl, nd) || !huff_make(lit, len, nl)) {
				p->bad = true;
				break;
			}
		} else {
			p->bad = true;
			break;
		}
		while (!p->bad && !p->done) {
			int s = sym(p, lit);
			if (s < 256) {
				put(p, (uint8_t)s);
				continue;
			}
			if (s == 256)
				break;
			s -= 257;
			if (s >= 29) { p->bad = true; break; }
			int n = lbase[s] + (int)get(p, lext[s]);
			int d = sym(p, dist);
			if (d >= 30) { p->bad = true; break; }
			uint32_t back = dbase[d] + get(p, dext[d]);
			if (back > p->wp) { p->bad = true; break; }
			while (n > 0 && !p->done && !p->bad) {
				/* as much as fits in the row and the window without wrapping or overlapping */
				uint32_t to = p->wp & 32767, from = (p->wp - back) & 32767;
				size_t k = (size_t)n, room = p->rowlen - p->rp;
				if (k > room) k = room;
				if (k > 32768 - to) k = 32768 - to;
				if (back == 1) {
					memset(p->win + to, p->win[from], k);
				} else {
					if (k > 32768 - from) k = 32768 - from;
					if (k > back) k = back;
					memmove(p->win + to, p->win + from, k);
				}
				memcpy(p->row + p->rp, p->win + to, k);
				p->wp += (uint32_t)k;
				p->rp += k;
				n -= (int)k;
				if (p->rp == p->rowlen)
					row_done(p);
			}
		}
	}
	free(lit);
}

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }

bool png_size(const uint8_t *d, size_t len, int *w, int *h)
{
	if (len < 33 || memcmp(d, "\x89PNG\r\n\x1a\n", 8) || memcmp(d + 12, "IHDR", 4))
		return false;
	uint32_t a = be32(d + 16), b = be32(d + 20);
	if (!a || !b || a > 8192 || b > 8192)
		return false;
	*w = (int)a;
	*h = (int)b;
	return true;
}

bool png_rows(uint8_t *d, size_t len, PngRow cb, void *user)
{
	int w, h;
	if (!png_size(d, len, &w, &h))
		return false;
	static const uint8_t chan[7] = { 1, 0, 3, 1, 2, 0, 4 };
	int color = d[25];
	if (d[24] != 8 || color > 6 || !chan[color] || d[28])
		return false;
	Png *p = calloc(1, sizeof *p);
	if (!p)
		return false;
	p->w = w;
	p->h = h;
	p->color = color;
	p->channels = chan[color];
	p->cb = cb;
	p->user = user;
	/* the image data's chunks are moved together, in place */
	size_t at = 33, n = 0;
	uint8_t *z = NULL;
	while (at + 12 <= len) {
		uint32_t l = be32(d + at);
		if (l > len - at - 12)
			break;
		const uint8_t *body = d + at + 8;
		if (!memcmp(d + at + 4, "PLTE", 4)) {
			p->plte = body;
			p->nplte = l;
		} else if (!memcmp(d + at + 4, "tRNS", 4)) {
			p->trns = body;
			p->ntrns = l;
		} else if (!memcmp(d + at + 4, "IDAT", 4)) {
			if (!z)
				z = d + at + 8;
			memmove(z + n, body, l);
			n += l;
		} else if (!memcmp(d + at + 4, "IEND", 4)) {
			break;
		}
		at += 12 + (size_t)l;
	}
	p->in = z;
	p->end = z + n;
	p->rowlen = (size_t)w * p->channels + 1;
	p->row = calloc(1, p->rowlen);
	p->prev = calloc(1, p->rowlen);
	p->rgba = malloc((size_t)w * 4);
	if (z && p->row && p->prev && p->rgba)
		inflate_png(p);
	bool ok = p->done && !p->bad;
	free(p->row);
	free(p->prev);
	free(p->rgba);
	free(p);
	return ok;
}
