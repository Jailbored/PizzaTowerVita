/* Minimal bzip2 decompressor, written from the format description.
 *
 * GameMaker stores texture pages as "2zoq" blobs: a small header followed by a
 * bzip2 stream holding the QOI-style page. Only decompression is needed and
 * CRCs are not checked (the data comes from the player's own game files).
 * Some pages use bzip2's legacy "randomised" blocks, which need the fixed
 * table below (part of the bzip2 file format, from libbzip2's randtable.c).
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static const int16_t rand_nums[512] = {
	619, 720, 127, 481, 931, 816, 813, 233, 566, 247, 985, 724, 205, 454, 863, 491,
	741, 242, 949, 214, 733, 859, 335, 708, 621, 574, 73, 654, 730, 472, 419, 436,
	278, 496, 867, 210, 399, 680, 480, 51, 878, 465, 811, 169, 869, 675, 611, 697,
	867, 561, 862, 687, 507, 283, 482, 129, 807, 591, 733, 623, 150, 238, 59, 379,
	684, 877, 625, 169, 643, 105, 170, 607, 520, 932, 727, 476, 693, 425, 174, 647,
	73, 122, 335, 530, 442, 853, 695, 249, 445, 515, 909, 545, 703, 919, 874, 474,
	882, 500, 594, 612, 641, 801, 220, 162, 819, 984, 589, 513, 495, 799, 161, 604,
	958, 533, 221, 400, 386, 867, 600, 782, 382, 596, 414, 171, 516, 375, 682, 485,
	911, 276, 98, 553, 163, 354, 666, 933, 424, 341, 533, 870, 227, 730, 475, 186,
	263, 647, 537, 686, 600, 224, 469, 68, 770, 919, 190, 373, 294, 822, 808, 206,
	184, 943, 795, 384, 383, 461, 404, 758, 839, 887, 715, 67, 618, 276, 204, 918,
	873, 777, 604, 560, 951, 160, 578, 722, 79, 804, 96, 409, 713, 940, 652, 934,
	970, 447, 318, 353, 859, 672, 112, 785, 645, 863, 803, 350, 139, 93, 354, 99,
	820, 908, 609, 772, 154, 274, 580, 184, 79, 626, 630, 742, 653, 282, 762, 623,
	680, 81, 927, 626, 789, 125, 411, 521, 938, 300, 821, 78, 343, 175, 128, 250,
	170, 774, 972, 275, 999, 639, 495, 78, 352, 126, 857, 956, 358, 619, 580, 124,
	737, 594, 701, 612, 669, 112, 134, 694, 363, 992, 809, 743, 168, 974, 944, 375,
	748, 52, 600, 747, 642, 182, 862, 81, 344, 805, 988, 739, 511, 655, 814, 334,
	249, 515, 897, 955, 664, 981, 649, 113, 974, 459, 893, 228, 433, 837, 553, 268,
	926, 240, 102, 654, 459, 51, 686, 754, 806, 760, 493, 403, 415, 394, 687, 700,
	946, 670, 656, 610, 738, 392, 760, 799, 887, 653, 978, 321, 576, 617, 626, 502,
	894, 679, 243, 440, 680, 879, 194, 572, 640, 724, 926, 56, 204, 700, 707, 151,
	457, 449, 797, 195, 791, 558, 945, 679, 297, 59, 87, 824, 713, 663, 412, 693,
	342, 606, 134, 108, 571, 364, 631, 212, 174, 643, 304, 329, 343, 97, 430, 751,
	497, 314, 983, 374, 822, 928, 140, 206, 73, 263, 980, 736, 876, 478, 430, 305,
	170, 514, 364, 692, 829, 82, 855, 953, 676, 246, 369, 970, 294, 750, 807, 827,
	150, 790, 288, 923, 804, 378, 215, 828, 592, 281, 565, 555, 710, 82, 896, 831,
	547, 261, 524, 462, 293, 465, 502, 56, 661, 821, 976, 991, 658, 869, 905, 758,
	745, 193, 768, 550, 608, 933, 378, 286, 215, 979, 792, 961, 61, 688, 793, 644,
	986, 403, 106, 366, 905, 644, 372, 567, 466, 434, 645, 210, 389, 550, 919, 135,
	780, 773, 635, 389, 707, 100, 626, 958, 165, 504, 920, 176, 193, 713, 857, 265,
	203, 50, 668, 108, 645, 990, 626, 197, 510, 357, 358, 850, 858, 364, 936, 638,
};

typedef struct {
	const uint8_t *p, *end;
	uint64_t buf;
	int nbits;
	int err;
} Bits;

static uint32_t getbits(Bits *b, int n)
{
	while (b->nbits < n) {
		if (b->p >= b->end) {
			b->err = 1;
			return 0;
		}
		b->buf = (b->buf << 8) | *b->p++;
		b->nbits += 8;
	}
	b->nbits -= n;
	return (uint32_t)(b->buf >> b->nbits) & ((1u << n) - 1);
}

#define MAX_GROUPS 6
#define MAX_ALPHA 258
#define MAX_CODE_LEN 23
#define GROUP_SIZE 50
#define FAST_BITS 10

typedef struct {
	int limit[MAX_CODE_LEN + 1], base[MAX_CODE_LEN + 1], perm[MAX_ALPHA];
	int minlen, maxlen;
	uint16_t fast[1 << FAST_BITS];   /* the next FAST_BITS bits -> symbol << 5 | code length; 0 = longer code */
} Huff;

static void huff_build(Huff *h, const uint8_t *len, int alpha)
{
	h->minlen = 32;
	h->maxlen = 0;
	for (int i = 0; i < alpha; i++) {
		if (len[i] > h->maxlen) h->maxlen = len[i];
		if (len[i] < h->minlen) h->minlen = len[i];
	}
	int pp = 0;
	for (int i = h->minlen; i <= h->maxlen; i++)
		for (int j = 0; j < alpha; j++)
			if (len[j] == i)
				h->perm[pp++] = j;
	int base[MAX_CODE_LEN + 2];
	memset(base, 0, sizeof(base));
	for (int i = 0; i < alpha; i++)
		base[len[i] + 1]++;
	for (int i = 1; i < MAX_CODE_LEN + 2; i++)
		base[i] += base[i - 1];
	memset(h->limit, 0, sizeof(h->limit));
	int vec = 0;
	for (int i = h->minlen; i <= h->maxlen; i++) {
		vec += base[i + 1] - base[i];
		h->limit[i] = vec - 1;
		vec <<= 1;
	}
	for (int i = h->minlen + 1; i <= h->maxlen; i++)
		base[i] = ((h->limit[i - 1] + 1) << 1) - base[i];
	memcpy(h->base, base, sizeof(h->base));
	/* codes run in order of length, then symbol: lay them out in the lookup table */
	memset(h->fast, 0, sizeof(h->fast));
	uint32_t code = 0;
	pp = 0;
	for (int n = h->minlen; n <= h->maxlen && n <= FAST_BITS; n++) {
		for (; code <= (uint32_t)h->limit[n] && h->limit[n] >= 0; code++, pp++) {
			uint32_t at = code << (FAST_BITS - n);
			for (uint32_t k = 0; k < 1u << (FAST_BITS - n) && at + k < 1u << FAST_BITS; k++)
				h->fast[at + k] = (uint16_t)(h->perm[pp] << 5 | n);
		}
		code <<= 1;
	}
}

static int huff_sym_slow(Bits *b, const Huff *h)
{
	int n = h->minlen;
	int v = (int)getbits(b, n);
	while (n <= h->maxlen && v > h->limit[n]) {
		n++;
		v = (v << 1) | (int)getbits(b, 1);
	}
	if (n > h->maxlen || b->err)
		return -1;
	int k = v - h->base[n];
	return (k >= 0 && k < MAX_ALPHA) ? h->perm[k] : -1;
}

static inline int huff_sym(Bits *b, const Huff *h)
{
	if (b->nbits < FAST_BITS && b->end - b->p >= 4) {
		b->buf = b->buf << 32 | (uint32_t)b->p[0] << 24 | b->p[1] << 16 | b->p[2] << 8 | b->p[3];
		b->p += 4;
		b->nbits += 32;
	}
	if (b->nbits >= FAST_BITS) {
		unsigned e = h->fast[b->buf >> (b->nbits - FAST_BITS) & ((1u << FAST_BITS) - 1)];
		if (e) {
			b->nbits -= e & 31;
			return (int)(e >> 5);
		}
	}
	return huff_sym_slow(b, h);
}

typedef struct {
	uint8_t *data;
	size_t len, cap;
} Out;

static inline int out_put(Out *o, uint8_t c, size_t n)
{
	if (n == 1 && o->len < o->cap) {
		o->data[o->len++] = c;
		return 0;
	}
	if (o->len + n > o->cap) {
		size_t nc = o->cap ? o->cap * 2 : 1 << 20;
		while (nc < o->len + n)
			nc *= 2;
		uint8_t *d = realloc(o->data, nc);
		if (!d)
			return -1;
		o->data = d;
		o->cap = nc;
	}
	memset(o->data + o->len, c, n);
	o->len += n;
	return 0;
}

/* Decodes one block. Returns 0 on success. */
static int block(Bits *b, int blocksize, uint32_t *tt, Out *o)
{
	getbits(b, 16);             /* block CRC */
	getbits(b, 16);
	bool randomised = getbits(b, 1) != 0;
	uint32_t origptr = getbits(b, 24);

	/* symbol map */
	uint8_t seq2byte[256];
	int ninuse = 0;
	uint32_t used16 = getbits(b, 16);
	for (int i = 0; i < 16; i++) {
		if (!(used16 & (0x8000u >> i)))
			continue;
		uint32_t bits = getbits(b, 16);
		for (int j = 0; j < 16; j++)
			if (bits & (0x8000u >> j))
				seq2byte[ninuse++] = (uint8_t)(i * 16 + j);
	}
	if (ninuse == 0)
		return -1;
	int alpha = ninuse + 2;

	int ngroups = (int)getbits(b, 3);
	int nsel = (int)getbits(b, 15);
	if (ngroups < 2 || ngroups > MAX_GROUPS || nsel < 1)
		return -1;
	uint8_t *sel = malloc(nsel);
	uint8_t mtfg[MAX_GROUPS];
	for (int i = 0; i < ngroups; i++)
		mtfg[i] = (uint8_t)i;
	for (int i = 0; i < nsel; i++) {
		int j = 0;
		while (getbits(b, 1)) {
			if (++j >= ngroups) { free(sel); return -1; }
		}
		uint8_t v = mtfg[j];
		for (; j > 0; j--)
			mtfg[j] = mtfg[j - 1];
		mtfg[0] = v;
		sel[i] = v;
	}

	Huff huff[MAX_GROUPS];
	for (int g = 0; g < ngroups; g++) {
		uint8_t len[MAX_ALPHA];
		int cur = (int)getbits(b, 5);
		for (int s = 0; s < alpha; s++) {
			for (;;) {
				if (cur < 1 || cur > 20) { free(sel); return -1; }
				if (!getbits(b, 1))
					break;
				cur += getbits(b, 1) ? -1 : 1;
			}
			len[s] = (uint8_t)cur;
		}
		huff_build(&huff[g], len, alpha);
	}

	/* MTF / RLE2 decode into tt */
	uint8_t mtf[256];
	for (int i = 0; i < 256; i++)
		mtf[i] = (uint8_t)i;
	uint32_t counts[256];
	memset(counts, 0, sizeof(counts));
	int n = 0, eob = ninuse + 1;
	int group = -1, left = 0;
	int run = 0, runbit = 1;
	for (;;) {
		if (left == 0) {
			if (++group >= nsel) { free(sel); return -1; }
			left = GROUP_SIZE;
		}
		left--;
		int sym = huff_sym(b, &huff[sel[group]]);
		if (sym < 0) { free(sel); return -1; }
		if (sym <= 1) {                     /* RUNA / RUNB */
			run += (sym + 1) * runbit;
			runbit <<= 1;
			if (run > blocksize) { free(sel); return -1; }
			continue;
		}
		if (run) {
			uint8_t c = seq2byte[mtf[0]];
			if (n + run > blocksize) { free(sel); return -1; }
			counts[c] += run;
			while (run--)
				tt[n++] = c;
			run = 0;
		}
		runbit = 1;
		if (sym == eob)
			break;
		int k = sym - 1;
		uint8_t v = mtf[k];
		memmove(mtf + 1, mtf, k);
		mtf[0] = v;
		uint8_t c = seq2byte[v];
		if (n >= blocksize) { free(sel); return -1; }
		counts[c]++;
		tt[n++] = c;
	}
	free(sel);
	if (origptr >= (uint32_t)n)
		return -1;

	/* inverse BWT */
	uint32_t cf[256], sum = 0;
	for (int i = 0; i < 256; i++) {
		cf[i] = sum;
		sum += counts[i];
	}
	for (int i = 0; i < n; i++) {
		uint8_t c = (uint8_t)(tt[i] & 0xff);
		tt[cf[c]++] |= (uint32_t)i << 8;
	}

	/* undo the initial run-length step while walking the BWT chain */
	uint32_t pos = tt[origptr] >> 8;
	int last = -1, same = 0;
	int r_togo = 0, r_pos = 0;
	for (int i = 0; i < n; i++) {
		pos = tt[pos];
		uint8_t c = (uint8_t)(pos & 0xff);
		pos >>= 8;
		if (randomised) {
			if (r_togo == 0) {
				r_togo = rand_nums[r_pos];
				r_pos = (r_pos + 1) & 511;
			}
			r_togo--;
			if (r_togo == 1)
				c ^= 1;
		}
		if (same == 4) {
			if (out_put(o, (uint8_t)last, c)) return -1;
			same = 0;
			last = -1;
			continue;
		}
		if (c == last) {
			same++;
		} else {
			same = 1;
			last = c;
		}
		if (out_put(o, c, 1)) return -1;
	}
	return 0;
}

/* Decompresses a whole .bz2 stream (or several concatenated). Returns a
 * malloc'd buffer and its length, or NULL on error. `hint` pre-sizes the
 * output when the caller knows the expected length. */
uint8_t *bz2_decompress(const uint8_t *in, size_t len, size_t hint, size_t *out_len)
{
	Bits b = { in, in + len, 0, 0, 0 };
	Out o = { NULL, 0, 0 };
	if (hint) {
		o.data = malloc(hint);
		o.cap = o.data ? hint : 0;
	}
	uint32_t *tt = NULL;
	int ttsize = 0;
	while (b.p < b.end || b.nbits >= 32) {
		/* stream header "BZh1".."BZh9" (byte aligned) */
		b.nbits -= b.nbits % 8;
		if (getbits(&b, 8) != 'B' || getbits(&b, 8) != 'Z' || getbits(&b, 8) != 'h')
			break;
		int level = (int)getbits(&b, 8) - '0';
		if (level < 1 || level > 9)
			goto fail;
		int blocksize = level * 100000;
		if (blocksize > ttsize) {
			free(tt);
			tt = malloc(blocksize * sizeof(uint32_t));
			ttsize = blocksize;
		}
		for (;;) {
			uint32_t m1 = getbits(&b, 24), m2 = getbits(&b, 24);
			if (b.err)
				goto fail;
			if (m1 == 0x314159 && m2 == 0x265359) {
				if (block(&b, blocksize, tt, &o) || b.err)
					goto fail;
			} else if (m1 == 0x177245 && m2 == 0x385090) {
				getbits(&b, 16);    /* combined CRC */
				getbits(&b, 16);
				break;
			} else {
				goto fail;
			}
		}
		if (b.err)
			goto fail;
	}
	free(tt);
	*out_len = o.len;
	return o.data;
fail:
	free(tt);
	free(o.data);
	return NULL;
}
