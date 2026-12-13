/* Language-level built-ins: math, strings, arrays, structs, ds_*, json,
 * buffers, ini and text files. */
#include "builtins.h"

#include <ctype.h>
#include <dirent.h>
#include <time.h>

/* ------------------------------------------------------------------ rng */

static uint64_t rng_state = 0x9e3779b97f4a7c15ull;

void rng_seed(uint32_t s)
{
	rng_state = 0x9e3779b97f4a7c15ull ^ ((uint64_t)s * 0xbf58476d1ce4e5b9ull);
	if (!rng_state)
		rng_state = 1;
}

double rng_real(void)
{
	rng_state ^= rng_state << 13;
	rng_state ^= rng_state >> 7;
	rng_state ^= rng_state << 17;
	return (rng_state >> 11) * (1.0 / 9007199254740992.0);
}

/* ----------------------------------------------------------------- math */

BI(abs) { UNUSED; *ret = rv_real(fabs(R(0))); }
BI(sign) { UNUSED; double d = R(0); *ret = rv_real(d > 0 ? 1 : d < 0 ? -1 : 0); }
BI(floor) { UNUSED; *ret = rv_real(gm_floor(R(0))); }
BI(ceil) { UNUSED; *ret = rv_real(gm_ceil(R(0))); }
BI(round) { UNUSED; *ret = rv_real(gm_nearbyint(R(0))); }
BI(frac) { UNUSED; double d = R(0); *ret = rv_real(d - trunc(d)); }
BI(sqrt) { UNUSED; *ret = rv_real(sqrt(R(0))); }
BI(sqr) { UNUSED; *ret = rv_real(R(0) * R(0)); }
BI(power) { UNUSED; *ret = rv_real(pow(R(0), R(1))); }
BI(sin) { UNUSED; *ret = rv_real(sin(R(0))); }
BI(cos) { UNUSED; *ret = rv_real(cos(R(0))); }
BI(arctan) { UNUSED; *ret = rv_real(atan(R(0))); }
BI(arctan2) { UNUSED; *ret = rv_real(atan2(R(0), R(1))); }
BI(radtodeg) { UNUSED; *ret = rv_real(R(0) * 180 / M_PI); }
BI(degtorad) { UNUSED; *ret = rv_real(R(0) * M_PI / 180); }
BI(min) { UNUSED; double m = R(0); for (int i = 1; i < argc; i++) m = fmin(m, R(i)); *ret = rv_real(m); }
BI(max) { UNUSED; double m = R(0); for (int i = 1; i < argc; i++) m = fmax(m, R(i)); *ret = rv_real(m); }
BI(clamp) { UNUSED; *ret = rv_real(fmin(fmax(R(0), R(1)), R(2))); }
BI(lerp) { UNUSED; *ret = rv_real(R(0) + (R(1) - R(0)) * R(2)); }

static int cmp_double(const void *a, const void *b)
{
	double x = *(const double *)a, y = *(const double *)b;
	return x < y ? -1 : x > y;
}

BI(median)
{
	UNUSED;
	if (argc == 0) { *ret = rv_real(0); return; }
	double *v = malloc(argc * sizeof(double));
	for (int i = 0; i < argc; i++)
		v[i] = R(i);
	qsort(v, argc, sizeof(double), cmp_double);
	*ret = rv_real(v[(argc - 1) / 2]);
	free(v);
}

BI(random) { UNUSED; *ret = rv_real(rng_real() * R(0)); }
BI(random_range) { UNUSED; double a = R(0), b = R(1); *ret = rv_real(a + rng_real() * (b - a)); }
BI(irandom) { UNUSED; int64_t n = I(0); *ret = rv_real(floor(rng_real() * (n + 1))); }
BI(irandom_range)
{
	UNUSED;
	int64_t a = I(0), b = I(1);
	if (a > b) { int64_t t = a; a = b; b = t; }
	*ret = rv_real(a + floor(rng_real() * (b - a + 1)));
}
BI(choose) { UNUSED; *ret = argc ? rv_copy(args[(int)(rng_real() * argc)]) : rv_undef(); }
int g_rng_fixed;   /* debug: PT_SEED, randomize() keeps the seed (repeatable runs) */
BI(randomize) { UNUSED; if (!g_rng_fixed) rng_seed((uint32_t)time(NULL)); *ret = rv_real(0); }

BI(point_direction)
{
	UNUSED;
	double d = atan2(-(R(3) - R(1)), R(2) - R(0)) * 180 / M_PI;
	*ret = rv_real(fmod(d + 360, 360));
}
BI(point_distance) { UNUSED; *ret = rv_real(hypot(R(2) - R(0), R(3) - R(1))); }
BI(lengthdir_x) { UNUSED; *ret = rv_real(R(0) * cos(R(1) * M_PI / 180)); }
BI(lengthdir_y) { UNUSED; *ret = rv_real(-R(0) * sin(R(1) * M_PI / 180)); }
BI(angle_difference)
{
	UNUSED;
	double d = fmod(R(0) - R(1), 360);
	if (d > 180) d -= 360;
	if (d < -180) d += 360;
	*ret = rv_real(d);
}
BI(point_in_rectangle)
{
	UNUSED;
	double px = R(0), py = R(1);
	*ret = rv_bool(px >= R(2) && px <= R(4) && py >= R(3) && py <= R(5));
}
BI(rectangle_in_rectangle)
{
	UNUSED;
	double ax1 = R(0), ay1 = R(1), ax2 = R(2), ay2 = R(3);
	double bx1 = R(4), by1 = R(5), bx2 = R(6), by2 = R(7);
	if (ax2 < bx1 || ax1 > bx2 || ay2 < by1 || ay1 > by2) { *ret = rv_real(0); return; }
	bool inside = ax1 >= bx1 && ax2 <= bx2 && ay1 >= by1 && ay2 <= by2;
	*ret = rv_real(inside ? 1 : 2);
}
/* which side of the line a-b the point is on */
static double tri_side(double px, double py, double ax, double ay, double bx, double by)
{
	return (bx - ax) * (py - ay) - (by - ay) * (px - ax);
}

static bool in_triangle(double px, double py, const double *t)
{
	double a = tri_side(px, py, t[0], t[1], t[2], t[3]), b = tri_side(px, py, t[2], t[3], t[4], t[5]),
	       c = tri_side(px, py, t[4], t[5], t[0], t[1]);
	return (a >= 0 && b >= 0 && c >= 0) || (a <= 0 && b <= 0 && c <= 0);
}

/* rectangle_in_triangle(left, top, right, bottom, x1, y1, x2, y2, x3, y3): 0 apart, 1 the
 * rectangle is inside the triangle, 2 they overlap. The alarm cameras of Don't Make a Sound
 * see the player with it. */
BI(rectangle_in_triangle)
{
	UNUSED;
	double l = fmin(R(0), R(2)), r = fmax(R(0), R(2)), t = fmin(R(1), R(3)), b = fmax(R(1), R(3));
	double v[6] = { R(4), R(5), R(6), R(7), R(8), R(9) };
	int in = in_triangle(l, t, v) + in_triangle(r, t, v) + in_triangle(r, b, v) + in_triangle(l, b, v);
	if (in == 4) {
		*ret = rv_real(1);
		return;
	}
	/* two convex shapes are apart exactly when a side of one of them separates them */
	bool apart = fmax(v[0], fmax(v[2], v[4])) < l || fmin(v[0], fmin(v[2], v[4])) > r ||
	             fmax(v[1], fmax(v[3], v[5])) < t || fmin(v[1], fmin(v[3], v[5])) > b;
	for (int i = 0; i < 3 && !apart; i++) {
		const double *p = &v[2 * i], *q = &v[2 * ((i + 1) % 3)], *o = &v[2 * ((i + 2) % 3)];
		double s = tri_side(o[0], o[1], p[0], p[1], q[0], q[1]);
		if (s == 0)
			continue;   /* a flat triangle */
		double sg = s > 0 ? 1 : -1;
		apart = sg * tri_side(l, t, p[0], p[1], q[0], q[1]) < 0 && sg * tri_side(r, t, p[0], p[1], q[0], q[1]) < 0 &&
		        sg * tri_side(r, b, p[0], p[1], q[0], q[1]) < 0 && sg * tri_side(l, b, p[0], p[1], q[0], q[1]) < 0;
	}
	*ret = rv_real(apart ? 0 : 2);
}

BI(make_color_rgb) { UNUSED; *ret = rv_real((double)((I(0) & 255) | ((I(1) & 255) << 8) | ((I(2) & 255) << 16))); }
BI(make_colour_hsv)
{
	UNUSED;
	double h = R(0) / 255.0 * 360, s = R(1) / 255.0, v = R(2) / 255.0;
	double c = v * s, x = c * (1 - fabs(fmod(h / 60, 2) - 1)), m = v - c;
	double r = 0, g = 0, b = 0;
	if (h < 60) { r = c; g = x; } else if (h < 120) { r = x; g = c; } else if (h < 180) { g = c; b = x; }
	else if (h < 240) { g = x; b = c; } else if (h < 300) { r = x; b = c; } else { r = c; b = x; }
	int R8 = (int)round((r + m) * 255), G8 = (int)round((g + m) * 255), B8 = (int)round((b + m) * 255);
	*ret = rv_real(R8 | (G8 << 8) | (B8 << 16));
}
BI(color_get_red) { UNUSED; *ret = rv_real(I(0) & 255); }
BI(color_get_green) { UNUSED; *ret = rv_real((I(0) >> 8) & 255); }
BI(color_get_blue) { UNUSED; *ret = rv_real((I(0) >> 16) & 255); }

/* ---------------------------------------------------------- conversions */

BI(real)
{
	UNUSED;
	if (argc && args[0].kind == VT_STRING)
		*ret = rv_real(strtod(args[0].s->text, NULL));
	else
		*ret = rv_real(R(0));
}
BI(int64) { UNUSED; *ret = rv_int64(argc && args[0].kind == VT_STRING ? strtoll(S(0), NULL, 10) : I(0)); }
BI(bool) { UNUSED; *ret = rv_bool(B(0)); }
BI(is_undefined) { UNUSED; *ret = rv_bool(argc && args[0].kind == VT_UNDEFINED); }
BI(is_array) { UNUSED; *ret = rv_bool(argc && args[0].kind == VT_ARRAY); }
BI(is_string) { UNUSED; *ret = rv_bool(argc && args[0].kind == VT_STRING); }
BI(is_real) { UNUSED; *ret = rv_bool(argc && (args[0].kind == VT_REAL || args[0].kind == VT_INT32)); }
BI(is_struct)
{
	UNUSED;
	*ret = rv_bool(argc && args[0].kind == VT_OBJECT && args[0].o && args[0].o->type == OBJ_STRUCT);
}

/* -------------------------------------------------------------- strings */

/* UTF-8 helpers: GameMaker indexes strings by character, from 1. */
static int utf8_len(const char *s)
{
	int n = 0;
	for (; *s; s++)
		if ((*s & 0xc0) != 0x80)
			n++;
	return n;
}

static const char *utf8_at(const char *s, int index)   /* 0-based char index */
{
	while (*s && index > 0) {
		s++;
		while ((*s & 0xc0) == 0x80)
			s++;
		index--;
	}
	return s;
}

static int utf8_char_bytes(const char *s)
{
	if (!*s) return 0;
	int n = 1;
	while ((s[n] & 0xc0) == 0x80)
		n++;
	return n;
}

static uint32_t utf8_decode(const char *s)
{
	const uint8_t *u = (const uint8_t *)s;
	if (u[0] < 0x80) return u[0];
	if ((u[0] & 0xe0) == 0xc0) return ((u[0] & 0x1f) << 6) | (u[1] & 0x3f);
	if ((u[0] & 0xf0) == 0xe0) return ((u[0] & 0x0f) << 12) | ((u[1] & 0x3f) << 6) | (u[2] & 0x3f);
	return ((u[0] & 0x07) << 18) | ((u[1] & 0x3f) << 12) | ((u[2] & 0x3f) << 6) | (u[3] & 0x3f);
}

static int utf8_encode(uint32_t c, char *out)
{
	if (c < 0x80) { out[0] = (char)c; return 1; }
	if (c < 0x800) { out[0] = (char)(0xc0 | (c >> 6)); out[1] = (char)(0x80 | (c & 0x3f)); return 2; }
	if (c < 0x10000) {
		out[0] = (char)(0xe0 | (c >> 12)); out[1] = (char)(0x80 | ((c >> 6) & 0x3f));
		out[2] = (char)(0x80 | (c & 0x3f)); return 3;
	}
	out[0] = (char)(0xf0 | (c >> 18)); out[1] = (char)(0x80 | ((c >> 12) & 0x3f));
	out[2] = (char)(0x80 | ((c >> 6) & 0x3f)); out[3] = (char)(0x80 | (c & 0x3f)); return 4;
}

BI(string)
{
	UNUSED;
	if (argc == 0) { *ret = rv_str(""); return; }
	GMString *fmt = rv_to_string(args[0]);
	if (argc == 1) { *ret = rv_strobj(fmt); return; }
	/* string("{0} and {1}", a, b) */
	int cap = fmt->len + 64, len = 0;
	char *out = malloc(cap);
	for (const char *p = fmt->text; *p; p++) {
		if (*p == '{' && isdigit((unsigned char)p[1])) {
			char *end;
			long k = strtol(p + 1, &end, 10);
			if (*end == '}' && k + 1 < argc) {
				GMString *a = rv_to_string(args[k + 1]);
				while (len + a->len + 1 >= cap)
					out = realloc(out, cap *= 2);
				memcpy(out + len, a->text, a->len);
				len += a->len;
				rv_release(rv_strobj(a));
				p = end;
				continue;
			}
		}
		if (len + 2 >= cap)
			out = realloc(out, cap *= 2);
		out[len++] = *p;
	}
	*ret = rv_strn(out, len);
	free(out);
	rv_release(rv_strobj(fmt));
}

/* Strings are immutable once built, so whether one is plain ASCII (no byte >= 0x80 and no
 * embedded NUL) is worked out once. For those, char index == byte index, which turns the
 * game's string_ord_at / string_char_at loops over long text from O(n^2) into O(n). */
static bool gstr_ascii(GMString *g)
{
	if (g->ascii < 0) {
		int a = 1;
		for (int i = 0; i < g->len; i++)
			if ((uint8_t)g->text[i] >= 0x80 || g->text[i] == 0) {
				a = 0;
				break;
			}
		g->ascii = a;
	}
	return g->ascii;
}

/* same as utf8_at(g->text, index); UTF-8 text resumes from the last position looked up,
 * so a loop walking the string forwards is O(1) per step */
static const char *gstr_at(GMString *g, int index)
{
	if (gstr_ascii(g))
		return g->text + (index < g->len ? index : g->len);
	if (index < g->ci) {
		g->ci = 0;
		g->bi = 0;
	}
	const char *p = utf8_at(g->text + g->bi, index - g->ci);
	/* only cache positions on a character (utf8_at stops early at the end of the text) */
	if (*p) {
		g->ci = index;
		g->bi = (int)(p - g->text);
	}
	return p;
}

BI(string_length)
{
	UNUSED;
	if (!argc || args[0].kind != VT_STRING)
		*ret = rv_real(0);
	else
		*ret = rv_real(gstr_ascii(args[0].s) ? args[0].s->len : utf8_len(args[0].s->text));
}
BI(string_byte_length) { UNUSED; *ret = rv_real(argc && args[0].kind == VT_STRING ? args[0].s->len : 0); }

BI(string_copy)
{
	UNUSED;
	GMString *src = rv_to_string(argc ? args[0] : rv_undef());
	int start = (int)I(1) - 1, count = (int)I(2);
	if (start < 0) start = 0;
	const char *a = gstr_at(src, start);
	const char *b = a;
	for (int i = 0; i < count && *b; i++)
		b += utf8_char_bytes(b);
	*ret = rv_strn(a, (int)(b - a));
	rv_release(rv_strobj(src));
}

BI(string_char_at)
{
	UNUSED;
	GMString *src = rv_to_string(argc ? args[0] : rv_undef());
	int idx = (int)I(1) - 1;
	if (idx < 0) idx = 0;
	const char *a = gstr_at(src, idx);
	*ret = rv_strn(a, utf8_char_bytes(a));
	rv_release(rv_strobj(src));
}

BI(string_ord_at)
{
	UNUSED;
	int idx = (int)I(1) - 1;
	if (idx < 0) idx = 0;
	const char *a = argc && args[0].kind == VT_STRING ? gstr_at(args[0].s, idx) : utf8_at(S(0), idx);
	*ret = rv_real(*a ? utf8_decode(a) : -1);
}

BI(string_byte_at)
{
	UNUSED;
	int idx = (int)I(1) - 1;
	*ret = rv_real(argc && args[0].kind == VT_STRING && idx >= 0 && idx < args[0].s->len ? (uint8_t)args[0].s->text[idx] : 0);
}

BI(ord) { UNUSED; *ret = rv_real(utf8_decode(S(0))); }
BI(chr) { UNUSED; char b[5]; int n = utf8_encode((uint32_t)I(0), b); *ret = rv_strn(b, n); }

BI(string_pos)
{
	UNUSED;
	const char *hay = S(1), *f = strstr(hay, S(0));
	if (!f || !*S(0)) { *ret = rv_real(0); return; }
	int n = 0;
	for (const char *p = hay; p < f; p++)
		if ((*p & 0xc0) != 0x80)
			n++;
	*ret = rv_real(n + 1);
}

BI(string_count)
{
	UNUSED;
	const char *needle = S(0), *hay = S(1);
	int n = 0, nl = (int)strlen(needle);
	if (nl)
		for (const char *p = strstr(hay, needle); p; p = strstr(p + nl, needle))
			n++;
	*ret = rv_real(n);
}

static RValue replace(const char *src, const char *from, const char *to, bool all)
{
	int fl = (int)strlen(from), tl = (int)strlen(to);
	if (!fl)
		return rv_str(src);
	int cap = (int)strlen(src) + 16, len = 0;
	char *out = malloc(cap);
	const char *p = src;
	bool done = false;
	while (*p) {
		if (!done && strncmp(p, from, fl) == 0) {
			while (len + tl + 1 >= cap)
				out = realloc(out, cap *= 2);
			memcpy(out + len, to, tl);
			len += tl;
			p += fl;
			if (!all)
				done = true;
			continue;
		}
		if (len + 2 >= cap)
			out = realloc(out, cap *= 2);
		out[len++] = *p++;
	}
	RValue r = rv_strn(out, len);
	free(out);
	return r;
}

BI(string_replace_all) { UNUSED; *ret = replace(S(0), S(1), S(2), true); }
BI(string_replace) { UNUSED; *ret = replace(S(0), S(1), S(2), false); }
BI(string_hash_to_newline) { UNUSED; *ret = replace(S(0), "#", "\n", true); }

BI(string_insert)
{
	UNUSED;
	const char *sub = S(0), *src = S(1);
	int idx = (int)I(2) - 1;
	if (idx < 0) idx = 0;
	const char *at = utf8_at(src, idx);
	int a = (int)(at - src), sl = (int)strlen(sub), rl = (int)strlen(at);
	GMString *s = str_new(NULL, a + sl + rl);
	memcpy(s->text, src, a);
	memcpy(s->text + a, sub, sl);
	memcpy(s->text + a + sl, at, rl);
	*ret = rv_strobj(s);
}

BI(string_delete)
{
	UNUSED;
	const char *src = S(0);
	int idx = (int)I(1) - 1, count = (int)I(2);
	if (idx < 0) idx = 0;
	const char *a = utf8_at(src, idx), *b = a;
	for (int i = 0; i < count && *b; i++)
		b += utf8_char_bytes(b);
	int la = (int)(a - src), lb = (int)strlen(b);
	GMString *s = str_new(NULL, la + lb);
	memcpy(s->text, src, la);
	memcpy(s->text + la, b, lb);
	*ret = rv_strobj(s);
}

static RValue map_chars(const char *src, int mode)
{
	int len = (int)strlen(src), n = 0;
	char *out = malloc(len + 1);
	for (int i = 0; i < len; i++) {
		unsigned char c = (unsigned char)src[i];
		switch (mode) {
		case 0: out[n++] = (char)toupper(c); break;
		case 1: out[n++] = (char)tolower(c); break;
		case 2: if (isdigit(c)) out[n++] = (char)c; break;
		case 3: if (isalpha(c)) out[n++] = (char)c; break;
		case 4: if (isalnum(c)) out[n++] = (char)c; break;
		}
	}
	RValue r = rv_strn(out, n);
	free(out);
	return r;
}

BI(string_upper) { UNUSED; *ret = map_chars(S(0), 0); }
BI(string_lower) { UNUSED; *ret = map_chars(S(0), 1); }
BI(string_digits) { UNUSED; *ret = map_chars(S(0), 2); }
BI(string_letters) { UNUSED; *ret = map_chars(S(0), 3); }
BI(string_lettersdigits) { UNUSED; *ret = map_chars(S(0), 4); }

BI(string_format)
{
	UNUSED;
	char buf[128];
	int tot = (int)I(1), dec = (int)I(2);
	snprintf(buf, sizeof(buf), "%*.*f", tot + (dec > 0 ? dec + 1 : 0), dec, R(0));
	*ret = rv_str(buf);
}

/* --------------------------------------------------------------- arrays */

BI(__NewGMLArray)
{
	UNUSED;
	GMArray *a = arr_new(argc);
	for (int i = 0; i < argc; i++)
		arr_set(a, i, rv_copy(args[i]));
	*ret = rv_array(a);
}

BI(array_create)
{
	UNUSED;
	int n = (int)I(0);
	if (n < 0) n = 0;
	GMArray *a = arr_new(n);
	for (int i = 0; i < n; i++)
		arr_set(a, i, argc > 1 ? rv_copy(args[1]) : rv_real(0));
	*ret = rv_array(a);
}

BI(array_length) { UNUSED; *ret = rv_real(argc && args[0].kind == VT_ARRAY ? args[0].a->len : 0); }

BI(array_get)
{
	UNUSED;
	*ret = argc && args[0].kind == VT_ARRAY ? rv_copy(arr_get(args[0].a, I(1))) : rv_undef();
}

BI(array_set)
{
	UNUSED;
	if (argc >= 3 && args[0].kind == VT_ARRAY)
		arr_set(args[0].a, I(1), rv_copy(args[2]));
	*ret = rv_undef();
}

BI(array_push)
{
	UNUSED;
	if (argc && args[0].kind == VT_ARRAY)
		for (int i = 1; i < argc; i++)
			arr_set(args[0].a, args[0].a->len, rv_copy(args[i]));
	*ret = rv_undef();
}

BI(array_pop)
{
	UNUSED;
	*ret = rv_undef();
	if (argc && args[0].kind == VT_ARRAY && args[0].a->len > 0) {
		GMArray *a = args[0].a;
		*ret = a->items[a->len - 1];
		a->items[a->len - 1] = rv_real(0);
		a->len--;
	}
}

BI(array_delete)
{
	UNUSED;
	*ret = rv_undef();
	if (!argc || args[0].kind != VT_ARRAY)
		return;
	GMArray *a = args[0].a;
	int idx = (int)I(1), n = argc > 2 ? (int)I(2) : 1;
	if (idx < 0 || idx >= a->len || n <= 0)
		return;
	if (idx + n > a->len)
		n = a->len - idx;
	for (int i = idx; i < idx + n; i++)
		rv_release(a->items[i]);
	memmove(a->items + idx, a->items + idx + n, (a->len - idx - n) * sizeof(RValue));
	a->len -= n;
	for (int i = a->len; i < a->len + n; i++)
		a->items[i] = rv_real(0);
}

BI(array_copy)
{
	UNUSED;
	*ret = rv_undef();
	if (argc < 5 || args[0].kind != VT_ARRAY || args[2].kind != VT_ARRAY)
		return;
	GMArray *dst = args[0].a, *src = args[2].a;
	int di = (int)I(1), si = (int)I(3), n = (int)I(4);
	RValue *tmp = malloc((n > 0 ? n : 1) * sizeof(RValue));
	for (int i = 0; i < n; i++)
		tmp[i] = rv_copy(arr_get(src, si + i));
	for (int i = 0; i < n; i++)
		arr_set(dst, di + i, tmp[i]);
	free(tmp);
}

static VM *sort_vm;
static RValue sort_fn;
static bool sort_asc;

static int sort_cmp(const void *a, const void *b)
{
	RValue x = *(const RValue *)a, y = *(const RValue *)b;
	if (sort_fn.kind != VT_UNDEFINED) {
		RValue pair[2] = { x, y };
		RValue r = vm_call_method(sort_vm, sort_fn, sort_vm->self, 2, pair);
		double d = rv_to_real(r);
		rv_release(r);
		return d < 0 ? -1 : d > 0;
	}
	bool ok;
	int c = rv_compare(x, y, &ok);
	return sort_asc ? c : -c;
}

BI(array_sort)
{
	UNUSED;
	*ret = rv_undef();
	if (!argc || args[0].kind != VT_ARRAY)
		return;
	sort_vm = vm;
	sort_fn = rv_undef();
	sort_asc = true;
	if (argc > 1) {
		if (args[1].kind == VT_OBJECT)
			sort_fn = args[1];
		else
			sort_asc = rv_to_bool(args[1]);
	}
	qsort(args[0].a->items, args[0].a->len, sizeof(RValue), sort_cmp);
}

/* ----------------------------------------------- structs and variables */

static GMObject *as_object(VM *vm, RValue v)
{
	return vm_resolve_instance(vm, v);
}

static RValue member_get(VM *vm, GMObject *o, const char *name)
{
	if (!o)
		return rv_undef();
	int b = bvar_lookup(name);
	RValue out;
	if (b >= 0 && bvar_get(vm, o, b, -1, &out))
		return out;
	int id = name_id(vm->data, name, false);
	if (id < 0)
		return rv_undef();
	for (GMObject *p = o; p; p = p->static_parent) {
		RValue *v = vm_map_get(&p->vars, id);
		if (v)
			return rv_copy(*v);
	}
	return rv_undef();
}

static bool member_exists(VM *vm, GMObject *o, const char *name)
{
	if (!o)
		return false;
	if (bvar_lookup(name) >= 0 && o->type == OBJ_INSTANCE)
		return true;
	int id = name_id(vm->data, name, false);
	if (id < 0)
		return false;
	for (GMObject *p = o; p; p = p->static_parent)
		if (vm_map_get(&p->vars, id))
			return true;
	return false;
}

static void member_set(VM *vm, GMObject *o, const char *name, RValue v)
{
	if (!o) {
		rv_release(v);
		return;
	}
	int b = bvar_lookup(name);
	if (b >= 0 && bvar_set(vm, o, b, -1, v))
		return;
	vm_map_set(&o->vars, name_id(vm->data, name, true), v);
}

BI(variable_global_exists) { UNUSED; *ret = rv_bool(member_exists(vm, vm->global, S(0))); }
BI(variable_global_get) { UNUSED; *ret = member_get(vm, vm->global, S(0)); }
BI(variable_global_set) { UNUSED; member_set(vm, vm->global, S(0), rv_copy(argc > 1 ? args[1] : rv_undef())); *ret = rv_undef(); }
BI(variable_instance_exists) { UNUSED; *ret = rv_bool(member_exists(vm, as_object(vm, args[0]), S(1))); }
BI(variable_instance_get) { UNUSED; *ret = member_get(vm, as_object(vm, args[0]), S(1)); }
BI(variable_instance_set) { UNUSED; member_set(vm, as_object(vm, args[0]), S(1), rv_copy(argc > 2 ? args[2] : rv_undef())); *ret = rv_undef(); }

BI(__NewGMLObject)
{
	UNUSED;
	GMObject *o = struct_new();
	*ret = rv_undef();
	if (argc < 1) {
		*ret = rv_obj(o);
		obj_release(o);
		return;
	}
	int code = -1;
	RValue fn = args[0];
	if (fn.kind == VT_OBJECT && fn.o && fn.o->type == OBJ_METHOD)
		code = ((Method *)fn.o)->func;
	else if (rv_is_number(fn) && rv_to_int(fn) < vm->data->nscripts)
		code = vm->data->script_code[rv_to_int(fn)];
	if (code >= 0) {
		o->ctor = code;
		o->static_parent = vm_statics_for(vm, code);
		o->static_parent->refs++;
		rv_release(vm_run_code(vm, code, o, vm->self, argc - 1, args + 1));
	}
	*ret = rv_obj(o);
	obj_release(o);
}

BI(__CopyStatic)
{
	UNUSED;
	/* inside a child constructor: chain its statics to the parent's */
	int child = vm_current_code();
	int64_t parent_script = I(0);
	if (child >= 0 && parent_script >= 0 && parent_script < vm->data->nscripts) {
		GMObject *cs = vm_statics_for(vm, child);
		GMObject *ps = vm_statics_for(vm, vm->data->script_code[parent_script]);
		if (cs != ps && !cs->static_parent) {
			cs->static_parent = ps;
			ps->refs++;
		}
	}
	*ret = rv_undef();
}

BI(__This) { UNUSED; *ret = rv_obj(vm->self); }
BI(__Other) { UNUSED; *ret = rv_obj(vm->other); }
BI(__Global) { UNUSED; *ret = rv_obj(vm->global); }
BI(__NullObject) { UNUSED; *ret = rv_undef(); }

BI(method)
{
	UNUSED;
	Method *m = calloc(1, sizeof(Method));
	m->hdr.refs = 1;
	m->hdr.type = OBJ_METHOD;
	m->hdr.ctor = -1;
	/* bind to the object the first argument names; functions declared in
	 * global scope stay unbound so they run with the caller's self */
	m->self = rv_undef();
	if (argc && args[0].kind != VT_UNDEFINED) {
		GMObject *o = vm_resolve_instance(vm, args[0]);
		if (o && o != vm->global)
			m->self = rv_obj(o);
	}
	RValue fn = argc > 1 ? args[1] : rv_undef();
	if (fn.kind == VT_OBJECT && fn.o && fn.o->type == OBJ_METHOD) {
		m->func = ((Method *)fn.o)->func;
		m->is_builtin = ((Method *)fn.o)->is_builtin;
	} else {
		int64_t idx = rv_to_int(fn);
		if (idx >= FUNCREF_BUILTIN_BASE) {
			FuncDef *f = &vm->data->funcs[idx - FUNCREF_BUILTIN_BASE];
			m->func = f->code >= 0 ? f->code : f->builtin;
			m->is_builtin = f->code < 0;
		} else if (idx >= 0 && idx < vm->data->nscripts) {
			m->func = vm->data->script_code[idx];
		}
	}
	*ret = rv_obj(&m->hdr);
	obj_release(&m->hdr);
}

BI(variable_struct_exists) { UNUSED; *ret = rv_bool(member_exists(vm, as_object(vm, args[0]), S(1))); }
BI(variable_struct_get) { UNUSED; *ret = member_get(vm, as_object(vm, args[0]), S(1)); }
BI(variable_struct_set) { UNUSED; member_set(vm, as_object(vm, args[0]), S(1), rv_copy(argc > 2 ? args[2] : rv_undef())); *ret = rv_undef(); }

BI(instanceof)
{
	UNUSED;
	*ret = rv_undef();
	if (!argc || args[0].kind != VT_OBJECT || !args[0].o)
		return;
	GMObject *o = args[0].o;
	if (o->type == OBJ_INSTANCE) { *ret = rv_str("instance"); return; }
	if (o->ctor < 0) { *ret = rv_str("Object"); return; }
	int sc = vm->data->code_script[o->ctor];
	const char *n = sc >= 0 ? vm->data->script_names[sc] : vm->data->code[o->ctor].name;
	if (strncmp(n, "gml_Script_", 11) == 0)
		n += 11;
	*ret = rv_str(n);
}

/* ------------------------------------------------------- ds containers */

enum { DS_LIST = 1, DS_MAP, DS_QUEUE, DS_STACK, DS_GRID };

typedef struct DsMap {
	RValue *keys, *vals;    /* in insertion order (ds_map_find_first/next walk it) */
	int count, cap;
	int *idx;               /* hash index of keys (slot -> key index, -1 empty), or NULL */
	int icap;               /* slots, a power of two */
	int slow;               /* keys the index can't place (see key_hash) */
	bool stale;             /* idx needs a rebuild (after a delete) */
} DsMap;

typedef struct Ds {
	int type;
	GMArray *list;          /* list / queue / stack */
	int head;               /* queue read position */
	DsMap map;
	RValue *grid;
	int gw, gh;
} Ds;

static Ds **ds_table;
static int ds_count, ds_cap;

static int ds_new(int type)
{
	int id = -1;
	for (int i = 0; i < ds_count; i++)
		if (!ds_table[i]) { id = i; break; }
	if (id < 0) {
		if (ds_count == ds_cap) {
			ds_cap = ds_cap ? ds_cap * 2 : 64;
			ds_table = realloc(ds_table, ds_cap * sizeof(Ds *));
		}
		id = ds_count++;
	}
	Ds *d = calloc(1, sizeof(Ds));
	d->type = type;
	if (type != DS_MAP && type != DS_GRID)
		d->list = arr_new(0);
	ds_table[id] = d;
	return id;
}

static Ds *ds_get(VM *vm, RValue idv, int type)
{
	int64_t id = rv_to_int(idv);
	if (id < 0 || id >= ds_count || !ds_table[id] || ds_table[id]->type != type) {
		vm_error(vm, "data structure %lld does not exist", (long long)id);
		return NULL;
	}
	return ds_table[id];
}

static void ds_free(int id)
{
	Ds *d = ds_table[id];
	if (!d)
		return;
	if (d->list)
		rv_release(rv_array(d->list));
	for (int i = 0; i < d->map.count; i++) {
		rv_release(d->map.keys[i]);
		rv_release(d->map.vals[i]);
	}
	free(d->map.keys);
	free(d->map.vals);
	free(d->map.idx);
	if (d->grid) {
		for (int i = 0; i < d->gw * d->gh; i++)
			rv_release(d->grid[i]);
		free(d->grid);
	}
	free(d);
	ds_table[id] = NULL;
}

/* list */
BI(ds_list_create) { UNUSED; *ret = rv_real(ds_new(DS_LIST)); }
BI(ds_list_destroy) { UNUSED; int64_t id = I(0); if (id >= 0 && id < ds_count) ds_free((int)id); *ret = rv_undef(); }
BI(ds_list_add)
{
	UNUSED;
	Ds *d = ds_get(vm, args[0], DS_LIST);
	for (int i = 1; d && i < argc; i++)
		arr_set(d->list, d->list->len, rv_copy(args[i]));
	*ret = rv_undef();
}
BI(ds_list_size) { UNUSED; Ds *d = ds_get(vm, args[0], DS_LIST); *ret = rv_real(d ? d->list->len : 0); }
BI(ds_list_empty) { UNUSED; Ds *d = ds_get(vm, args[0], DS_LIST); *ret = rv_bool(!d || d->list->len == 0); }
BI(ds_list_clear)
{
	UNUSED;
	Ds *d = ds_get(vm, args[0], DS_LIST);
	if (d && d->list && d->list->refs == 1) {
		/* in place (~50 a frame in a level: a free and two callocs each were the cost) */
		GMArray *a = d->list;
		for (int i = 0; i < a->len; i++) {
			rv_release(a->items[i]);
			memset(&a->items[i], 0, sizeof(RValue));
			a->items[i].kind = VT_REAL;   /* as arr_new: unused slots read as 0 */
		}
		a->len = 0;
		a->owner = 0;
	} else if (d) {
		rv_release(rv_array(d->list));
		d->list = arr_new(0);
	}
	*ret = rv_undef();
}
BI(ds_list_find_value)
{
	UNUSED;
	Ds *d = ds_get(vm, args[0], DS_LIST);
	*ret = d ? rv_copy(arr_get(d->list, I(1))) : rv_undef();
}
BI(ds_list_find_index)
{
	UNUSED;
	Ds *d = ds_get(vm, args[0], DS_LIST);
	*ret = rv_real(-1);
	for (int i = 0; d && i < d->list->len; i++)
		if (rv_equal(d->list->items[i], args[1])) { *ret = rv_real(i); break; }
}
BI(ds_list_set)
{
	UNUSED;
	Ds *d = ds_get(vm, args[0], DS_LIST);
	if (d) arr_set(d->list, I(1), rv_copy(args[2]));
	*ret = rv_undef();
}
BI(ds_list_delete)
{
	UNUSED;
	Ds *d = ds_get(vm, args[0], DS_LIST);
	int idx = (int)I(1);
	if (d && idx >= 0 && idx < d->list->len) {
		GMArray *a = d->list;
		rv_release(a->items[idx]);
		memmove(a->items + idx, a->items + idx + 1, (a->len - idx - 1) * sizeof(RValue));
		a->len--;
		a->items[a->len] = rv_real(0);
	}
	*ret = rv_undef();
}
BI(ds_list_insert)
{
	UNUSED;
	Ds *d = ds_get(vm, args[0], DS_LIST);
	int idx = (int)I(1);
	if (d && idx >= 0) {
		GMArray *a = d->list;
		if (idx > a->len) idx = a->len;
		arr_set(a, a->len, rv_real(0));
		rv_release(a->items[a->len - 1]);
		memmove(a->items + idx + 1, a->items + idx, (a->len - 1 - idx) * sizeof(RValue));
		a->items[idx] = rv_copy(args[2]);
	}
	*ret = rv_undef();
}
BI(ds_list_copy)
{
	UNUSED;
	Ds *dst = ds_get(vm, args[0], DS_LIST), *src = ds_get(vm, args[1], DS_LIST);
	if (dst && src) {
		GMArray *a = arr_new(src->list->len);
		for (int i = 0; i < src->list->len; i++)
			arr_set(a, i, rv_copy(src->list->items[i]));
		rv_release(rv_array(dst->list));
		dst->list = a;
	}
	*ret = rv_undef();
}
BI(ds_list_shuffle)
{
	UNUSED;
	Ds *d = ds_get(vm, args[0], DS_LIST);
	for (int i = d ? d->list->len - 1 : 0; i > 0; i--) {
		int j = (int)(rng_real() * (i + 1));
		RValue t = d->list->items[i];
		d->list->items[i] = d->list->items[j];
		d->list->items[j] = t;
	}
	*ret = rv_undef();
}

/* map
 * Keys are kept in insertion order and found through a hash index once a map has 8 or more.
 * Equality is rv_equal's: strings by text, numbers within GM_EPSILON (1e-5). A number within
 * 1e-5 of an integer hashes as that integer, so numbers that compare equal share a bucket.
 * Other numbers, instances (equal to their id) and other kinds can't be hashed that way:
 * maps holding such keys ("slow" > 0), and such queries, use the plain scan. */
#define MAP_INDEX_MIN 8

static bool key_hash(RValue k, uint32_t *h)
{
	if (k.kind == VT_STRING) {
		uint32_t x = 2166136261u;
		for (const unsigned char *c = (const unsigned char *)k.s->text; *c; c++)
			x = (x ^ *c) * 16777619u;
		*h = x;
		return true;
	}
	if (rv_is_number(k)) {
		double v = rv_to_real(k), r = floor(v + 0.5);
		if (!(fabs(v - r) <= 0.00001) || fabs(r) > 9e15)
			return false;
		uint64_t u = (uint64_t)(int64_t)r * 0x9E3779B97F4A7C15ull;
		*h = (uint32_t)(u >> 32) ^ 0x5bd1e995u;
		return true;
	}
	return false;
}

static void map_index_put(DsMap *m, int i)
{
	uint32_t h;
	if (!key_hash(m->keys[i], &h)) {
		m->slow++;
		return;
	}
	for (uint32_t j = h & (m->icap - 1);; j = (j + 1) & (m->icap - 1))
		if (m->idx[j] < 0) {
			m->idx[j] = i;
			return;
		}
}

static void map_reindex(DsMap *m)
{
	int want = 16;
	while (want < m->count * 2)
		want <<= 1;
	if (m->icap != want) {
		free(m->idx);
		m->idx = malloc(want * sizeof(int));
		m->icap = want;
	}
	memset(m->idx, 0xff, want * sizeof(int));
	m->slow = 0;
	m->stale = false;
	for (int i = 0; i < m->count; i++)
		map_index_put(m, i);
}

static int map_find(DsMap *m, RValue key)
{
	uint32_t h;
	if (m->count >= MAP_INDEX_MIN && key_hash(key, &h)) {
		if (!m->idx || m->stale)
			map_reindex(m);
		if (!m->slow) {
			int found = -1;
			for (uint32_t j = h & (m->icap - 1);; j = (j + 1) & (m->icap - 1)) {
				int i = m->idx[j];
				if (i < 0)
					break;
				if (rv_equal(m->keys[i], key)) {
					found = i;
					break;
				}
			}
			static int check = -1;   /* PT_MAP_CHECK=1: compare with the plain scan */
			if (check < 0)
				check = getenv("PT_MAP_CHECK") != NULL;
			if (check) {
				static unsigned long n, bad;
				int lin = -1;
				for (int i = 0; i < m->count && lin < 0; i++)
					if (m->keys[i].kind == key.kind || (rv_is_number(m->keys[i]) && rv_is_number(key)))
						if (rv_equal(m->keys[i], key))
							lin = i;
				if (lin != found && bad++ < 20)
					fprintf(stderr, "[map] MISMATCH: index %d, scan %d (%d keys)\n", found, lin, m->count);
				if ((++n & 0xffff) == 0)
					fprintf(stderr, "[map] check: %lu lookups, %lu mismatches\n", n, bad);
			}
			return found;
		}
	}
	for (int i = 0; i < m->count; i++)
		if (m->keys[i].kind == key.kind || (rv_is_number(m->keys[i]) && rv_is_number(key)))
			if (rv_equal(m->keys[i], key))
				return i;
	return -1;
}

int dsmap_new(void) { return ds_new(DS_MAP); }

void dsmap_put(int id, RValue key, RValue val)
{
	DsMap *m = &ds_table[id]->map;
	int i = map_find(m, key);
	if (i >= 0) {
		rv_release(key);
		rv_release(m->vals[i]);
		m->vals[i] = val;
		return;
	}
	if (m->count == m->cap) {
		m->cap = m->cap ? m->cap * 2 : 8;
		m->keys = realloc(m->keys, m->cap * sizeof(RValue));
		m->vals = realloc(m->vals, m->cap * sizeof(RValue));
	}
	m->keys[m->count] = key;
	m->vals[m->count] = val;
	m->count++;
	if (m->idx && !m->stale) {   /* keep the index current, growing it at half full */
		if (m->count * 2 > m->icap)
			m->stale = true;
		else
			map_index_put(m, m->count - 1);
	}
}

BI(ds_map_create) { UNUSED; *ret = rv_real(ds_new(DS_MAP)); }
BI(ds_map_destroy) { UNUSED; int64_t id = I(0); if (id >= 0 && id < ds_count) ds_free((int)id); *ret = rv_undef(); }
BI(ds_map_set)
{
	UNUSED;
	if (ds_get(vm, args[0], DS_MAP))
		dsmap_put((int)I(0), rv_copy(args[1]), rv_copy(argc > 2 ? args[2] : rv_undef()));
	*ret = rv_undef();
}
BI(ds_map_add)
{
	UNUSED;
	Ds *d = ds_get(vm, args[0], DS_MAP);
	*ret = rv_bool(false);
	if (d && map_find(&d->map, args[1]) < 0) {
		dsmap_put((int)I(0), rv_copy(args[1]), rv_copy(args[2]));
		*ret = rv_bool(true);
	}
}
BI(ds_map_find_value)
{
	UNUSED;
	Ds *d = ds_get(vm, args[0], DS_MAP);
	int i = d ? map_find(&d->map, args[1]) : -1;
	*ret = i >= 0 ? rv_copy(d->map.vals[i]) : rv_undef();
}
BI(ds_map_exists)
{
	UNUSED;
	Ds *d = ds_get(vm, args[0], DS_MAP);
	*ret = rv_bool(d && map_find(&d->map, args[1]) >= 0);
}
BI(ds_map_delete)
{
	UNUSED;
	Ds *d = ds_get(vm, args[0], DS_MAP);
	int i = d ? map_find(&d->map, args[1]) : -1;
	if (i >= 0) {
		rv_release(d->map.keys[i]);
		rv_release(d->map.vals[i]);
		memmove(d->map.keys + i, d->map.keys + i + 1, (d->map.count - i - 1) * sizeof(RValue));
		memmove(d->map.vals + i, d->map.vals + i + 1, (d->map.count - i - 1) * sizeof(RValue));
		d->map.count--;
		d->map.stale = true;   /* the keys after i moved */
	}
	*ret = rv_undef();
}
BI(ds_map_size) { UNUSED; Ds *d = ds_get(vm, args[0], DS_MAP); *ret = rv_real(d ? d->map.count : 0); }
BI(ds_map_empty) { UNUSED; Ds *d = ds_get(vm, args[0], DS_MAP); *ret = rv_bool(!d || !d->map.count); }
BI(ds_map_find_first)
{
	UNUSED;
	Ds *d = ds_get(vm, args[0], DS_MAP);
	*ret = d && d->map.count ? rv_copy(d->map.keys[0]) : rv_undef();
}
BI(ds_map_find_next)
{
	UNUSED;
	Ds *d = ds_get(vm, args[0], DS_MAP);
	int i = d ? map_find(&d->map, args[1]) : -1;
	*ret = (i >= 0 && i + 1 < d->map.count) ? rv_copy(d->map.keys[i + 1]) : rv_undef();
}

/* queue / stack */
BI(ds_queue_create) { UNUSED; *ret = rv_real(ds_new(DS_QUEUE)); }
BI(ds_queue_destroy) { UNUSED; int64_t id = I(0); if (id >= 0 && id < ds_count) ds_free((int)id); *ret = rv_undef(); }
BI(ds_queue_enqueue)
{
	UNUSED;
	Ds *d = ds_get(vm, args[0], DS_QUEUE);
	for (int i = 1; d && i < argc; i++)
		arr_set(d->list, d->list->len, rv_copy(args[i]));
	*ret = rv_undef();
}
BI(ds_queue_dequeue)
{
	UNUSED;
	Ds *d = ds_get(vm, args[0], DS_QUEUE);
	*ret = rv_undef();
	if (d && d->head < d->list->len) {
		*ret = d->list->items[d->head];
		d->list->items[d->head] = rv_real(0);
		d->head++;
		if (d->head == d->list->len) {
			d->list->len = 0;
			d->head = 0;
		}
	}
}
BI(ds_queue_head)
{
	UNUSED;
	Ds *d = ds_get(vm, args[0], DS_QUEUE);
	*ret = d && d->head < d->list->len ? rv_copy(d->list->items[d->head]) : rv_undef();
}
BI(ds_queue_size) { UNUSED; Ds *d = ds_get(vm, args[0], DS_QUEUE); *ret = rv_real(d ? d->list->len - d->head : 0); }
BI(ds_queue_empty) { UNUSED; Ds *d = ds_get(vm, args[0], DS_QUEUE); *ret = rv_bool(!d || d->list->len == d->head); }
BI(ds_queue_clear)
{
	UNUSED;
	Ds *d = ds_get(vm, args[0], DS_QUEUE);
	if (d) { rv_release(rv_array(d->list)); d->list = arr_new(0); d->head = 0; }
	*ret = rv_undef();
}
BI(ds_stack_create) { UNUSED; *ret = rv_real(ds_new(DS_STACK)); }
BI(ds_stack_destroy) { UNUSED; int64_t id = I(0); if (id >= 0 && id < ds_count) ds_free((int)id); *ret = rv_undef(); }
BI(ds_stack_push)
{
	UNUSED;
	Ds *d = ds_get(vm, args[0], DS_STACK);
	for (int i = 1; d && i < argc; i++)
		arr_set(d->list, d->list->len, rv_copy(args[i]));
	*ret = rv_undef();
}
BI(ds_stack_pop)
{
	UNUSED;
	Ds *d = ds_get(vm, args[0], DS_STACK);
	*ret = rv_undef();
	if (d && d->list->len) {
		*ret = d->list->items[--d->list->len];
		d->list->items[d->list->len] = rv_real(0);
	}
}
BI(ds_stack_size) { UNUSED; Ds *d = ds_get(vm, args[0], DS_STACK); *ret = rv_real(d ? d->list->len : 0); }
BI(ds_stack_empty) { UNUSED; Ds *d = ds_get(vm, args[0], DS_STACK); *ret = rv_bool(!d || !d->list->len); }
BI(ds_stack_clear)
{
	UNUSED;
	Ds *d = ds_get(vm, args[0], DS_STACK);
	if (d) { rv_release(rv_array(d->list)); d->list = arr_new(0); }
	*ret = rv_undef();
}

/* grid */
BI(ds_grid_create)
{
	UNUSED;
	int id = ds_new(DS_GRID);
	Ds *d = ds_table[id];
	d->gw = (int)I(0);
	d->gh = (int)I(1);
	d->grid = calloc((size_t)(d->gw * d->gh > 0 ? d->gw * d->gh : 1), sizeof(RValue));
	for (int i = 0; i < d->gw * d->gh; i++)
		d->grid[i] = rv_real(0);
	*ret = rv_real(id);
}
static RValue *grid_cell(Ds *d, int64_t x, int64_t y)
{
	if (!d || x < 0 || y < 0 || x >= d->gw || y >= d->gh)
		return NULL;
	return &d->grid[y * d->gw + x];
}
BI(ds_grid_get) { UNUSED; RValue *c = grid_cell(ds_get(vm, args[0], DS_GRID), I(1), I(2)); *ret = c ? rv_copy(*c) : rv_undef(); }
BI(ds_grid_set)
{
	UNUSED;
	RValue *c = grid_cell(ds_get(vm, args[0], DS_GRID), I(1), I(2));
	if (c) { rv_release(*c); *c = rv_copy(args[3]); }
	*ret = rv_undef();
}
BI(ds_grid_add)
{
	UNUSED;
	RValue *c = grid_cell(ds_get(vm, args[0], DS_GRID), I(1), I(2));
	if (c) {
		RValue n = (c->kind == VT_STRING || args[3].kind == VT_STRING) ? rv_copy(args[3]) : rv_real(rv_to_real(*c) + R(3));
		rv_release(*c);
		*c = n;
	}
	*ret = rv_undef();
}
BI(ds_grid_clear)
{
	UNUSED;
	Ds *d = ds_get(vm, args[0], DS_GRID);
	for (int i = 0; d && i < d->gw * d->gh; i++) {
		rv_release(d->grid[i]);
		d->grid[i] = rv_copy(args[1]);
	}
	*ret = rv_undef();
}
BI(ds_grid_width) { UNUSED; Ds *d = ds_get(vm, args[0], DS_GRID); *ret = rv_real(d ? d->gw : 0); }
BI(ds_grid_height) { UNUSED; Ds *d = ds_get(vm, args[0], DS_GRID); *ret = rv_real(d ? d->gh : 0); }
static void grid_find(Ds *d, RValue *args, int argc, bool want_x, RValue *ret)
{
	int x1 = (int)I(1), y1 = (int)I(2), x2 = (int)I(3), y2 = (int)I(4);
	for (int y = y1; d && y <= y2; y++)
		for (int x = x1; x <= x2; x++) {
			RValue *c = grid_cell(d, x, y);
			if (c && rv_equal(*c, args[5])) { *ret = rv_real(want_x ? x : y); return; }
		}
	*ret = rv_real(-1);
}
BI(ds_grid_value_x) { UNUSED; grid_find(ds_get(vm, args[0], DS_GRID), args, argc, true, ret); }
BI(ds_grid_value_y) { UNUSED; grid_find(ds_get(vm, args[0], DS_GRID), args, argc, false, ret); }

BI(ds_exists)
{
	UNUSED;
	int64_t id = I(0);
	int type = (int)I(1);
	/* ds_type_map=1, list=2, stack=3, queue=4, grid=5 in GameMaker */
	static const int map_type[] = { 0, DS_MAP, DS_LIST, DS_STACK, DS_QUEUE, DS_GRID };
	bool ok = id >= 0 && id < ds_count && ds_table[id] && type >= 1 && type <= 5 && ds_table[id]->type == map_type[type];
	*ret = rv_bool(ok);
}

/* ----------------------------------------------------------------- json */

typedef struct { const char *p; VM *vm; } Json;

static void json_ws(Json *j) { while (*j->p && isspace((unsigned char)*j->p)) j->p++; }

static RValue json_value(Json *j);

static RValue json_string(Json *j)
{
	j->p++;   /* opening quote */
	int cap = 32, len = 0;
	char *out = malloc(cap);
	while (*j->p && *j->p != '"') {
		char c = *j->p++;
		if (c == '\\') {
			char e = *j->p++;
			switch (e) {
			case 'n': c = '\n'; break;
			case 't': c = '\t'; break;
			case 'r': c = '\r'; break;
			case 'b': c = '\b'; break;
			case 'f': c = '\f'; break;
			case 'u': {
				char hex[5] = {0};
				memcpy(hex, j->p, 4);
				j->p += 4;
				char b[5];
				int n = utf8_encode((uint32_t)strtol(hex, NULL, 16), b);
				while (len + n + 1 >= cap) out = realloc(out, cap *= 2);
				memcpy(out + len, b, n);
				len += n;
				continue;
			}
			default: c = e; break;
			}
		}
		if (len + 2 >= cap) out = realloc(out, cap *= 2);
		out[len++] = c;
	}
	if (*j->p == '"') j->p++;
	RValue r = rv_strn(out, len);
	free(out);
	return r;
}

static RValue json_value(Json *j)
{
	json_ws(j);
	char c = *j->p;
	if (c == '{') {
		j->p++;
		GMObject *o = struct_new();
		json_ws(j);
		while (*j->p && *j->p != '}') {
			json_ws(j);
			RValue k = json_string(j);
			json_ws(j);
			if (*j->p == ':') j->p++;
			RValue v = json_value(j);
			vm_map_set(&o->vars, name_id(j->vm->data, k.s->text, true), v);
			rv_release(k);
			json_ws(j);
			if (*j->p == ',') j->p++;
			json_ws(j);
		}
		if (*j->p == '}') j->p++;
		RValue r = rv_obj(o);
		obj_release(o);
		return r;
	}
	if (c == '[') {
		j->p++;
		GMArray *a = arr_new(0);
		json_ws(j);
		while (*j->p && *j->p != ']') {
			arr_set(a, a->len, json_value(j));
			json_ws(j);
			if (*j->p == ',') j->p++;
			json_ws(j);
		}
		if (*j->p == ']') j->p++;
		return rv_array(a);
	}
	if (c == '"')
		return json_string(j);
	if (strncmp(j->p, "true", 4) == 0) { j->p += 4; return rv_bool(true); }
	if (strncmp(j->p, "false", 5) == 0) { j->p += 5; return rv_bool(false); }
	if (strncmp(j->p, "null", 4) == 0) { j->p += 4; return rv_undef(); }
	char *end;
	double d = strtod(j->p, &end);
	if (end == j->p) { j->p++; return rv_undef(); }
	j->p = end;
	return rv_real(d);
}

BI(json_parse)
{
	UNUSED;
	Json j = { S(0), vm };
	*ret = json_value(&j);
}

typedef struct { char *buf; int len, cap; } Sb;
static void sb_add(Sb *b, const char *s, int n)
{
	while (b->len + n + 1 >= b->cap)
		b->buf = realloc(b->buf, b->cap = b->cap ? b->cap * 2 : 256);
	memcpy(b->buf + b->len, s, n);
	b->len += n;
	b->buf[b->len] = 0;
}

static void json_write(VM *vm, Sb *b, RValue v)
{
	if (v.kind == VT_STRING) {
		sb_add(b, "\"", 1);
		for (const char *p = v.s->text; *p; p++) {
			if (*p == '"' || *p == '\\') { sb_add(b, "\\", 1); sb_add(b, p, 1); }
			else if (*p == '\n') sb_add(b, "\\n", 2);
			else sb_add(b, p, 1);
		}
		sb_add(b, "\"", 1);
	} else if (v.kind == VT_ARRAY) {
		sb_add(b, "[", 1);
		for (int i = 0; i < v.a->len; i++) {
			if (i) sb_add(b, ",", 1);
			json_write(vm, b, v.a->items[i]);
		}
		sb_add(b, "]", 1);
	} else if (v.kind == VT_OBJECT && v.o && v.o->type == OBJ_STRUCT) {
		sb_add(b, "{", 1);
		bool first = true;
		for (int i = 0; i < v.o->vars.cap; i++) {
			if (v.o->vars.keys[i] < 0)
				continue;
			if (!first) sb_add(b, ",", 1);
			first = false;
			const char *k = vm->data->var_names[v.o->vars.keys[i]];
			RValue ks = rv_str(k);
			json_write(vm, b, ks);
			rv_release(ks);
			sb_add(b, ":", 1);
			json_write(vm, b, v.o->vars.vals[i]);
		}
		sb_add(b, "}", 1);
	} else if (v.kind == VT_UNDEFINED) {
		sb_add(b, "null", 4);
	} else if (v.kind == VT_BOOL) {
		sb_add(b, v.r > 0.5 ? "true" : "false", v.r > 0.5 ? 4 : 5);
	} else {
		char num[64];
		double d = rv_to_real(v);
		if (d == floor(d) && fabs(d) < 1e15)
			snprintf(num, sizeof(num), "%.1f", d);
		else
			snprintf(num, sizeof(num), "%.17g", d);
		sb_add(b, num, (int)strlen(num));
	}
}

BI(json_stringify)
{
	UNUSED;
	Sb b = {0};
	json_write(vm, &b, argc ? args[0] : rv_undef());
	*ret = rv_strn(b.buf ? b.buf : "", b.len);
	free(b.buf);
}

/* --------------------------------------------------------------- paths */

char g_game_dir[512] = ".";
#ifdef _WIN32
#include <direct.h>
#define MKDIR(p) _mkdir(p)
#else
#include <sys/stat.h>
#define MKDIR(p) mkdir((p), 0755)
#endif

char g_save_dir[512] = ".";

/* time spent opening, reading and writing the game's files, for the Vita's [spike] lines;
 * a single access over 20 ms gets an [io] line of its own */
uint64_t g_io_us;
unsigned g_io_n;
uint64_t plat_time_us(void);
static void io_done(uint64_t t0, const char *what, const char *path, long bytes)
{
	uint64_t us = plat_time_us() - t0;
	g_io_us += us;
	g_io_n++;
	if (us > 20000)
		fprintf(stderr, "[io] %s %s (%ld bytes): %.1f ms\n", what, path, bytes, us / 1000.0);
}

static bool file_readable(const char *p)
{
	uint64_t t0 = plat_time_us();
	FILE *f = fopen(p, "rb");
	if (f) fclose(f);
	io_done(t0, "exists", p, 0);
	return f != NULL;
}

/* While the level select is on (levelselect.c) the save slots live in files of their own,
 * saveData1.ini -> saveData1_levelselect.ini (and saveData1N.ini): levels started from that menu and finished
 * never touch the player's real progress. Other files (options) are shared. */
static const char *slot_file(const char *name, char *buf, size_t n)
{
	if (!g_lsel_enabled)
		return name;
	const char *base = name;
	for (const char *c = name; *c; c++)
		if (*c == '/' || *c == 92)
			base = c + 1;
	if (strncmp(base, "saveData", 8) != 0 || base[8] < '0' || base[8] > '9')
		return name;
	int stem = strcmp(base + 9, ".ini") == 0 ? 9 : strcmp(base + 9, "N.ini") == 0 ? 10 : 0;   /* N: The Noise's file */
	if (!stem)
		return name;
	snprintf(buf, n, "%.*s%.*s_levelselect.ini", (int)(base - name), name, stem, base);
	return buf;
}

void path_for_read(const char *name, char *out, size_t n)
{
	char sb[512];
	name = slot_file(name, sb, sizeof sb);
	snprintf(out, n, "%s/%s", g_save_dir, name);
	if (file_readable(out))
		return;
	snprintf(out, n, "%s/%s", g_game_dir, name);
}

/* creates every missing directory leading up to the file at path */
static void make_parent_dirs(const char *path)
{
	char buf[1024];
	snprintf(buf, sizeof buf, "%s", path);
	for (char *p = buf + 1; *p; p++) {
		if (*p != '/' && *p != 92)   /* 92 = backslash */
			continue;
		char c = *p;
		*p = 0;
		if (!(p == buf + 2 && buf[1] == ':'))   /* skip drive roots like C: */
			MKDIR(buf);
		*p = c;
	}
}

void path_for_write(const char *name, char *out, size_t n)
{
	char sb[512];
	name = slot_file(name, sb, sizeof sb);
	snprintf(out, n, "%s/%s", g_save_dir, name);
	make_parent_dirs(out);
}

static char *read_file(const char *path, long *len_out)
{
	uint64_t t0 = plat_time_us();
	FILE *f = fopen(path, "rb");
	if (!f) {
		io_done(t0, "read (missing)", path, 0);
		return NULL;
	}
	fseek(f, 0, SEEK_END);
	long len = ftell(f);
	fseek(f, 0, SEEK_SET);
	char *buf = malloc(len + 1);
	len = (long)fread(buf, 1, len, f);
	buf[len] = 0;
	fclose(f);
	io_done(t0, "read", path, len);
	if (len_out)
		*len_out = len;
	return buf;
}

static bool write_file(const char *path, const void *data, long n)
{
	uint64_t t0 = plat_time_us();
	FILE *f = fopen(path, "wb");
	if (f) {
		fwrite(data, 1, n, f);
		fclose(f);
	}
	io_done(t0, "write", path, n);
	return f != NULL;
}

BI(file_exists) { UNUSED; char p[1024]; path_for_read(S(0), p, sizeof(p)); *ret = rv_bool(file_readable(p)); }
BI(file_delete)
{
	UNUSED;
	char p[1024];
	path_for_write(S(0), p, sizeof(p));
	uint64_t t0 = plat_time_us();
	*ret = rv_bool(remove(p) == 0);
	io_done(t0, "delete", p, 0);
}
/* file_find: lists a directory under the save folder, then the game folder */
static char **found;
static int nfound, found_pos;

static bool wild_match(const char *pat, const char *s)
{
	if (!*pat)
		return !*s;
	if (*pat == '*')
		return wild_match(pat + 1, s) || (*s && wild_match(pat, s + 1));
	if (*s && (*pat == '?' || tolower((unsigned char)*pat) == tolower((unsigned char)*s)))
		return wild_match(pat + 1, s + 1);
	return false;
}

static void find_dir(const char *base, const char *dir, const char *pat)
{
	char p[1024];
	snprintf(p, sizeof(p), "%s/%s", base, dir);
	DIR *d = opendir(p);
	if (!d)
		return;
	struct dirent *e;
	while ((e = readdir(d))) {
		if (e->d_name[0] == '.' || !wild_match(pat, e->d_name))
			continue;
		bool dup = false;
		for (int i = 0; i < nfound && !dup; i++)
			dup = strcmp(found[i], e->d_name) == 0;
		if (dup)
			continue;
		found = realloc(found, (nfound + 1) * sizeof(char *));
		found[nfound++] = strdup(e->d_name);
	}
	closedir(d);
}

static void find_clear(void)
{
	for (int i = 0; i < nfound; i++)
		free(found[i]);
	free(found);
	found = NULL;
	nfound = found_pos = 0;
}

BI(file_find_first)
{
	UNUSED;
	find_clear();
	char mask[512];
	snprintf(mask, sizeof(mask), "%s", S(0));
	for (char *c = mask; *c; c++)
		if (*c == '\\') *c = '/';
	char *slash = strrchr(mask, '/');
	const char *pat = "*";
	char dir[512] = ".";
	if (slash) {
		*slash = 0;
		snprintf(dir, sizeof(dir), "%s", mask);
		if (slash[1])
			pat = slash + 1;
	} else if (mask[0]) {
		pat = mask;
	}
	find_dir(g_save_dir, dir, pat);
	find_dir(g_game_dir, dir, pat);
	*ret = rv_str(nfound ? found[found_pos++] : "");
}
BI(file_find_next) { UNUSED; *ret = rv_str(found_pos < nfound ? found[found_pos++] : ""); }
BI(file_find_close) { UNUSED; find_clear(); *ret = rv_undef(); }

BI(string_split)
{
	UNUSED;
	const char *src = S(0), *sep = S(1);
	bool remove_empty = B(2);
	int sl = (int)strlen(sep);
	GMArray *a = arr_new(0);
	if (!sl) {
		arr_set(a, 0, rv_str(src));
		*ret = rv_array(a);
		return;
	}
	const char *p = src;
	for (;;) {
		const char *f = strstr(p, sep);
		int n = f ? (int)(f - p) : (int)strlen(p);
		if (n || !remove_empty)
			arr_set(a, a->len, rv_strn(p, n));
		if (!f)
			break;
		p = f + sl;
	}
	*ret = rv_array(a);
}

/* text files */
typedef struct { char *data; long len, pos; } TextFile;
static TextFile *text_files[32];

char g_lang_file[256];   /* the language file read last, for font_add (draw.c) */
BI(file_text_open_read)
{
	UNUSED;
	if (strncmp(S(0), "lang/", 5) == 0)
		snprintf(g_lang_file, sizeof g_lang_file, "%s", S(0));
	char p[1024];
	path_for_read(S(0), p, sizeof(p));
	long len;
	char *d = read_file(p, &len);
	*ret = rv_real(-1);
	if (!d)
		return;
	for (int i = 0; i < 32; i++) {
		if (!text_files[i]) {
			text_files[i] = calloc(1, sizeof(TextFile));
			text_files[i]->data = d;
			text_files[i]->len = len;
			*ret = rv_real(i);
			return;
		}
	}
	free(d);
}
static TextFile *tf(int64_t id) { return (id >= 0 && id < 32) ? text_files[id] : NULL; }
BI(file_text_eof) { UNUSED; TextFile *f = tf(I(0)); *ret = rv_bool(!f || f->pos >= f->len); }
BI(file_text_read_string)
{
	UNUSED;
	TextFile *f = tf(I(0));
	if (!f) { *ret = rv_str(""); return; }
	long s = f->pos;
	while (f->pos < f->len && f->data[f->pos] != '\n' && f->data[f->pos] != '\r')
		f->pos++;
	*ret = rv_strn(f->data + s, (int)(f->pos - s));
}
BI(file_text_readln)
{
	UNUSED;
	TextFile *f = tf(I(0));
	if (!f) { *ret = rv_str(""); return; }
	long s = f->pos;
	while (f->pos < f->len && f->data[f->pos] != '\n')
		f->pos++;
	long e = f->pos;
	if (f->pos < f->len)
		f->pos++;
	*ret = rv_strn(f->data + s, (int)(e - s));
}
BI(file_text_close)
{
	UNUSED;
	TextFile *f = tf(I(0));
	if (f) { free(f->data); free(f); text_files[I(0)] = NULL; }
	*ret = rv_undef();
}

/* ------------------------------------------------------------------ ini */

typedef struct { char *section, *key, *value; } IniEntry;
static IniEntry *ini;
static int nini, cap_ini;
static char ini_path[1024];
static bool ini_open_file, ini_dirty;

/* (section, key) -> entry index + 1, open addressing. The game's save file has a few
 * thousand entries: looking each one up with a scan made opening and closing it take
 * ~100 ms on the Vita (a hitch at the end of every level). */
static int *ini_ht;
static uint32_t ini_hcap;   /* a power of two, at least twice nini */

static uint32_t ini_hash(const char *sec, const char *key)
{
	uint32_t h = 2166136261u;
	for (const char *s = sec; *s; s++)
		h = (h ^ (uint8_t)*s) * 16777619u;
	h = (h ^ 0xff) * 16777619u;   /* separator: "a" + "bc" differs from "ab" + "c" */
	for (const char *s = key; *s; s++)
		h = (h ^ (uint8_t)*s) * 16777619u;
	return h;
}

/* the slot holding (sec, key), or the empty slot where it would go */
static uint32_t ini_slot(const char *sec, const char *key)
{
	uint32_t i = ini_hash(sec, key) & (ini_hcap - 1);
	while (ini_ht[i]) {
		const IniEntry *e = &ini[ini_ht[i] - 1];
		if (strcmp(e->key, key) == 0 && strcmp(e->section, sec) == 0)
			break;
		i = (i + 1) & (ini_hcap - 1);
	}
	return i;
}

static void ini_rehash(uint32_t cap)
{
	free(ini_ht);
	ini_hcap = cap;
	ini_ht = calloc(cap, sizeof(int));
	for (int i = 0; i < nini; i++)
		ini_ht[ini_slot(ini[i].section, ini[i].key)] = i + 1;
}

static void ini_clear(void)
{
	for (int i = 0; i < nini; i++) {
		free(ini[i].section);
		free(ini[i].key);
		free(ini[i].value);
	}
	nini = 0;
	if (ini_ht)
		memset(ini_ht, 0, ini_hcap * sizeof(int));
}

static void ini_add(const char *sec, const char *key, const char *val)
{
	if (!ini_ht || (uint32_t)(nini + 1) * 2 > ini_hcap)
		ini_rehash(ini_hcap ? ini_hcap * 2 : 256);
	uint32_t slot = ini_slot(sec, key);
	if (ini_ht[slot]) {
		IniEntry *e = &ini[ini_ht[slot] - 1];
		free(e->value);
		e->value = strdup(val);
		return;
	}
	if (nini == cap_ini) {
		cap_ini = cap_ini ? cap_ini * 2 : 64;
		ini = realloc(ini, cap_ini * sizeof(IniEntry));
	}
	ini[nini].section = strdup(sec);
	ini[nini].key = strdup(key);
	ini[nini].value = strdup(val);
	nini++;
	ini_ht[slot] = nini;
}

static void trim(char *s)
{
	char *e = s + strlen(s);
	while (e > s && isspace((unsigned char)e[-1]))
		*--e = 0;
	char *b = s;
	while (*b && isspace((unsigned char)*b))
		b++;
	memmove(s, b, strlen(b) + 1);
}

static void ini_parse(const char *text)
{
	ini_clear();
	char sec[256] = "";
	const char *p = text;
	while (*p) {
		const char *e = strchr(p, '\n');
		int n = e ? (int)(e - p) : (int)strlen(p);
		char line[2048];
		if (n >= (int)sizeof(line)) n = sizeof(line) - 1;
		memcpy(line, p, n);
		line[n] = 0;
		trim(line);
		if (line[0] == '[') {
			char *c = strchr(line, ']');
			if (c) *c = 0;
			snprintf(sec, sizeof(sec), "%s", line + 1);
		} else if (line[0] && line[0] != ';') {
			char *eq = strchr(line, '=');
			if (eq) {
				*eq = 0;
				char *k = line, *v = eq + 1;
				trim(k);
				trim(v);
				int vl = (int)strlen(v);
				if (vl >= 2 && v[0] == '"' && v[vl - 1] == '"') {
					v[vl - 1] = 0;
					v++;
				}
				ini_add(sec, k, v);
			}
		}
		p += n;
		if (*p == '\n' || e) p = e ? e + 1 : p;
	}
}

static char *ini_serialize(void)
{
	Sb b = {0};
	sb_add(&b, "", 0);
	/* sections in the order they first appear, each with its keys in entry order: number
	 * the sections (a hash of their names), then list the entries section by section */
	int *sid = malloc((nini + 1) * sizeof(int)), *first = malloc((nini + 1) * sizeof(int));
	int *cnt = calloc(nini + 1, sizeof(int)), *order = malloc((nini + 1) * sizeof(int));
	uint32_t scap = 64;
	while (scap < (uint32_t)nini * 2)
		scap *= 2;
	int *sh = calloc(scap, sizeof(int));   /* section id + 1 */
	int nsec = 0;
	for (int i = 0; i < nini; i++) {
		uint32_t h = ini_hash(ini[i].section, "") & (scap - 1);
		while (sh[h] && strcmp(ini[first[sh[h] - 1]].section, ini[i].section) != 0)
			h = (h + 1) & (scap - 1);
		if (!sh[h]) {
			first[nsec] = i;
			sh[h] = ++nsec;
		}
		sid[i] = sh[h] - 1;
		cnt[sid[i]]++;
	}
	for (int s = 0, at = 0; s < nsec; s++) {   /* counts -> start positions */
		int c = cnt[s];
		cnt[s] = at;
		at += c;
	}
	for (int i = 0; i < nini; i++)
		order[cnt[sid[i]]++] = i;
	for (int k = 0, s = -1; k < nini; k++) {
		const IniEntry *e = &ini[order[k]];
		if (sid[order[k]] != s) {
			s = sid[order[k]];
			sb_add(&b, "[", 1);
			sb_add(&b, e->section, (int)strlen(e->section));
			sb_add(&b, "]\r\n", 3);
		}
		sb_add(&b, e->key, (int)strlen(e->key));
		sb_add(&b, "=\"", 2);
		sb_add(&b, e->value, (int)strlen(e->value));
		sb_add(&b, "\"\r\n", 3);
	}
	free(sid);
	free(first);
	free(cnt);
	free(order);
	free(sh);
	return b.buf;
}

/* The game opens its save from a string many times in a row (get_percentage reads every
 * level's figures that way, at the end of a level: ~50 ms on the Vita). The entries of
 * the last text opened stay parsed after ini_close, with that text and their written-out
 * form, while nothing was written: opening the same text again reuses them. */
static bool ini_is_open;
static bool ini_mod;          /* written to since it was parsed */
static char *ini_src;         /* the text the entries were parsed from (while !ini_mod) */
static size_t ini_srclen;
static char *ini_out;         /* ini_serialize() of the entries (while !ini_mod) */

static void ini_forget(void)
{
	free(ini_src);
	free(ini_out);
	ini_src = ini_out = NULL;
}

static void ini_load(const char *text)
{
	size_t n = strlen(text);
	if (ini_src && !ini_mod && n == ini_srclen && memcmp(text, ini_src, n) == 0) {
		ini_is_open = true;   /* the same text as last time: the entries are still there */
		return;
	}
	ini_forget();
	ini_parse(text);
	ini_src = malloc(n + 1);
	memcpy(ini_src, text, n + 1);
	ini_srclen = n;
	ini_mod = false;
	ini_is_open = true;
}

static void ini_changed(void)
{
	ini_mod = true;
	ini_dirty = true;
	ini_forget();
}

BI(ini_open)
{
	UNUSED;
	char p[1024];
	path_for_read(S(0), p, sizeof(p));
	char *text = read_file(p, NULL);
	ini_load(text ? text : "");
	free(text);
	path_for_write(S(0), ini_path, sizeof(ini_path));
	ini_open_file = true;
	ini_dirty = false;
	*ret = rv_undef();
}
BI(ini_open_from_string)
{
	UNUSED;
	ini_load(S(0));
	ini_open_file = false;
	ini_path[0] = 0;
	*ret = rv_undef();
}
BI(ini_close)
{
	UNUSED;
	if (!ini_out || ini_mod) {
		free(ini_out);
		ini_out = ini_serialize();
	}
	if (ini_open_file && ini_dirty && ini_path[0])
		write_file(ini_path, ini_out, (long)strlen(ini_out));
	*ret = rv_str(ini_out);
	if (ini_mod) {   /* changed: the next open parses whatever it is given */
		ini_forget();
		ini_clear();
		ini_mod = false;
	}
	ini_is_open = false;
	ini_open_file = false;
}
static const char *ini_find(const char *sec, const char *key)
{
	if (!ini_is_open || !ini_ht || nini == 0)
		return NULL;
	uint32_t slot = ini_slot(sec, key);
	return ini_ht[slot] ? ini[ini_ht[slot] - 1].value : NULL;
}
BI(ini_read_real)
{
	UNUSED;
	const char *v = ini_find(S(0), S(1));
	*ret = v ? rv_real(strtod(v, NULL)) : rv_real(R(2));
}
BI(ini_read_string)
{
	UNUSED;
	const char *v = ini_find(S(0), S(1));
	*ret = v ? rv_str(v) : rv_strobj(rv_to_string(argc > 2 ? args[2] : rv_undef()));
}
BI(ini_write_real)
{
	UNUSED;
	GMString *s = rv_to_string(rv_real(R(2)));
	ini_changed();
	ini_add(S(0), S(1), s->text);
	rv_release(rv_strobj(s));
	*ret = rv_undef();
}
BI(ini_write_string)
{
	UNUSED;
	GMString *s = rv_to_string(argc > 2 ? args[2] : rv_undef());
	ini_changed();
	ini_add(S(0), S(1), s->text);
	rv_release(rv_strobj(s));
	*ret = rv_undef();
}
BI(ini_section_exists)
{
	UNUSED;
	bool found = false;
	for (int i = 0; ini_is_open && i < nini && !found; i++)
		found = strcmp(ini[i].section, S(0)) == 0;
	*ret = rv_bool(found);
}
BI(ini_section_delete)
{
	UNUSED;
	int w = 0;
	for (int i = 0; i < nini; i++) {
		if (strcmp(ini[i].section, S(0)) == 0) {
			free(ini[i].section); free(ini[i].key); free(ini[i].value);
		} else {
			ini[w++] = ini[i];
		}
	}
	nini = w;
	if (ini_ht)
		ini_rehash(ini_hcap);   /* the entries moved */
	ini_changed();
	*ret = rv_undef();
}

/* -------------------------------------------------------------- buffers */

typedef struct { uint8_t *data; int size, pos, type, align; } Buffer;
static Buffer *buffers[256];

static Buffer *buf_get(int64_t id) { return (id >= 0 && id < 256) ? buffers[id] : NULL; }

static int buf_new(int size, int type, int align)
{
	for (int i = 0; i < 256; i++) {
		if (!buffers[i]) {
			Buffer *b = calloc(1, sizeof(Buffer));
			b->size = size;
			b->data = calloc(size > 0 ? size : 1, 1);
			b->type = type;
			b->align = align > 0 ? align : 1;
			buffers[i] = b;
			return i;
		}
	}
	return -1;
}

BI(buffer_create) { UNUSED; *ret = rv_real(buf_new((int)I(0), (int)I(1), (int)I(2))); }
BI(buffer_delete)
{
	UNUSED;
	Buffer *b = buf_get(I(0));
	if (b) { free(b->data); free(b); buffers[I(0)] = NULL; }
	*ret = rv_undef();
}
BI(buffer_get_size) { UNUSED; Buffer *b = buf_get(I(0)); *ret = rv_real(b ? b->size : 0); }
BI(buffer_tell) { UNUSED; Buffer *b = buf_get(I(0)); *ret = rv_real(b ? b->pos : 0); }
BI(buffer_get_address) { UNUSED; Buffer *b = buf_get(I(0)); RValue r = {0}; r.p = b ? b->data : NULL; r.kind = VT_PTR; *ret = r; }
BI(buffer_seek)
{
	UNUSED;
	Buffer *b = buf_get(I(0));
	if (b) {
		int base = I(1) == 0 ? 0 : I(1) == 1 ? b->pos : b->size;
		b->pos = base + (int)I(2);
		if (b->pos < 0) b->pos = 0;
	}
	*ret = rv_undef();
}
BI(buffer_resize)
{
	UNUSED;
	Buffer *b = buf_get(I(0));
	int n = (int)I(1);
	if (b && n > 0) {
		b->data = realloc(b->data, n);
		if (n > b->size) memset(b->data + b->size, 0, n - b->size);
		b->size = n;
	}
	*ret = rv_undef();
}

static int type_bytes(int t)
{
	switch (t) {
	case 1: case 2: case 10: return 1;
	case 3: case 4: case 7: return 2;
	case 5: case 6: case 8: return 4;
	case 9: case 12: return 8;
	default: return 0;
	}
}

static bool buf_ensure(Buffer *b, int need)
{
	if (b->pos + need <= b->size)
		return true;
	if (b->type != 1)   /* only grow buffers grow */
		return false;
	int n = b->size ? b->size : 16;
	while (n < b->pos + need)
		n *= 2;
	b->data = realloc(b->data, n);
	memset(b->data + b->size, 0, n - b->size);
	b->size = n;
	return true;
}

static void buf_write_val(Buffer *b, int t, RValue v, int at)
{
	int save = b->pos;
	if (at >= 0) b->pos = at;
	if (t == 11 || t == 13) {
		GMString *s = rv_to_string(v);
		int n = s->len + (t == 11 ? 1 : 0);
		if (buf_ensure(b, n)) {
			memcpy(b->data + b->pos, s->text, n);
			b->pos += n;
		}
		rv_release(rv_strobj(s));
	} else {
		int n = type_bytes(t);
		if (n && buf_ensure(b, n)) {
			uint8_t tmp[8];
			double d = rv_to_real(v);
			int64_t i = rv_to_int(v);
			switch (t) {
			case 1: case 2: case 10: tmp[0] = (uint8_t)i; break;
			case 3: case 4: { uint16_t x = (uint16_t)i; memcpy(tmp, &x, 2); break; }
			case 5: case 6: { uint32_t x = (uint32_t)i; memcpy(tmp, &x, 4); break; }
			case 8: { float f = (float)d; memcpy(tmp, &f, 4); break; }
			case 9: memcpy(tmp, &d, 8); break;
			case 12: memcpy(tmp, &i, 8); break;
			default: memset(tmp, 0, 8); break;
			}
			memcpy(b->data + b->pos, tmp, n);
			b->pos += n;
		}
	}
	if (at >= 0) b->pos = save;
}

BI(buffer_write)
{
	UNUSED;
	Buffer *b = buf_get(I(0));
	if (b) buf_write_val(b, (int)I(1), args[2], -1);
	*ret = rv_real(0);
}
BI(buffer_poke)
{
	UNUSED;
	Buffer *b = buf_get(I(0));
	if (b) buf_write_val(b, (int)I(2), args[3], (int)I(1));
	*ret = rv_undef();
}
BI(buffer_fill)
{
	UNUSED;
	Buffer *b = buf_get(I(0));
	if (b) {
		int off = (int)I(1), t = (int)I(2), size = (int)I(4), n = type_bytes(t);
		for (int p = off; n && p + n <= off + size && p + n <= b->size; p += n)
			buf_write_val(b, t, args[3], p);
	}
	*ret = rv_undef();
}
BI(buffer_read)
{
	UNUSED;
	Buffer *b = buf_get(I(0));
	int t = (int)I(1);
	*ret = rv_undef();
	if (!b)
		return;
	if (t == 11 || t == 13) {
		int s = b->pos;
		while (b->pos < b->size && b->data[b->pos])
			b->pos++;
		*ret = rv_strn((const char *)b->data + s, b->pos - s);
		if (b->pos < b->size) b->pos++;
		return;
	}
	int n = type_bytes(t);
	if (!n || b->pos + n > b->size)
		return;
	uint8_t *p = b->data + b->pos;
	b->pos += n;
	switch (t) {
	case 1: *ret = rv_real(p[0]); break;
	case 2: *ret = rv_real((int8_t)p[0]); break;
	case 10: *ret = rv_bool(p[0] != 0); break;
	case 3: { uint16_t x; memcpy(&x, p, 2); *ret = rv_real(x); break; }
	case 4: { int16_t x; memcpy(&x, p, 2); *ret = rv_real(x); break; }
	case 5: { uint32_t x; memcpy(&x, p, 4); *ret = rv_real(x); break; }
	case 6: { int32_t x; memcpy(&x, p, 4); *ret = rv_real(x); break; }
	case 8: { float f; memcpy(&f, p, 4); *ret = rv_real(f); break; }
	case 9: { double d; memcpy(&d, p, 8); *ret = rv_real(d); break; }
	case 12: { int64_t x; memcpy(&x, p, 8); *ret = rv_int64(x); break; }
	}
}
BI(buffer_copy)
{
	UNUSED;
	Buffer *s = buf_get(I(0)), *d = buf_get(I(3));
	int so = (int)I(1), n = (int)I(2), dof = (int)I(4);
	if (s && d && so >= 0 && n > 0 && so + n <= s->size) {
		if (dof + n > d->size && d->type == 1) {
			d->data = realloc(d->data, dof + n);
			memset(d->data + d->size, 0, dof + n - d->size);
			d->size = dof + n;
		}
		if (dof + n <= d->size)
			memmove(d->data + dof, s->data + so, n);
	}
	*ret = rv_undef();
}
static void group_path(const char *name, char *out, size_t n);
BI(buffer_save)
{
	UNUSED;
	Buffer *b = buf_get(I(0));
	char p[1024], name[512];
	group_path(S(1), name, sizeof(name));
	path_for_write(name, p, sizeof(p));
	if (b)
		write_file(p, b->data, b->size);
	*ret = rv_undef();
}
BI(buffer_load)
{
	UNUSED;
	char p[1024];
	path_for_read(S(0), p, sizeof(p));
	long len;
	char *d = read_file(p, &len);
	*ret = rv_real(-1);
	if (!d)
		return;
	int id = buf_new((int)len, 1, 1);
	if (id >= 0)
		memcpy(buffers[id]->data, d, len);
	free(d);
	*ret = rv_real(id);
}

/* Async save/load: the work happens immediately, and the Async Save/Load
 * event (Other 72) is raised on the next frame with async_load = {id, status}.
 * Operations between buffer_async_group_begin/end report as one group. */
static int next_async_id = 1;
static struct { int id; bool status; } async_queue[64];
static int nasync;
static bool in_group, group_ok;
static char group_dir[256];   /* the group name is a subfolder of the save folder */

static void group_path(const char *name, char *out, size_t n)
{
	if (in_group && group_dir[0])
		snprintf(out, n, "%s/%s", group_dir, name);
	else
		snprintf(out, n, "%s", name);
}

static int async_complete(bool ok)
{
	if (in_group) {
		group_ok &= ok;
		return 0;
	}
	int id = next_async_id++;
	if (nasync < 64) {
		async_queue[nasync].id = id;
		async_queue[nasync].status = ok;
		nasync++;
	}
	return id;
}

extern int32_t g_async_load;

void async_dispatch(VM *vm)
{
	int n = nasync;
	nasync = 0;
	for (int i = 0; i < n; i++) {
		int map = dsmap_new();
		dsmap_put(map, rv_str("id"), rv_real(async_queue[i].id));
		dsmap_put(map, rv_str("status"), rv_bool(async_queue[i].status));
		g_async_load = map;
		event_for_all(vm, EV_OTHER, 72);
		g_async_load = -1;
		ds_free(map);
	}
}
BI(buffer_save_async)
{
	UNUSED;
	Buffer *b = buf_get(I(0));
	char p[1024], name[512];
	group_path(S(1), name, sizeof(name));
	path_for_write(name, p, sizeof(p));
	bool ok = false;
	if (b) {
		int off = (int)I(2), n = (int)I(3);
		if (off < 0) off = 0;
		if (off > b->size) off = b->size;
		if (n <= 0 || off + n > b->size) n = b->size - off;
		ok = write_file(p, b->data + off, n);
	}
	*ret = rv_real(async_complete(ok));
}
BI(buffer_load_async)
{
	UNUSED;
	Buffer *b = buf_get(I(0));
	char p[1024], name[512];
	group_path(S(1), name, sizeof(name));
	path_for_read(name, p, sizeof(p));
	long len;
	char *d = read_file(p, &len);
	if (b && d) {
		int off = (int)I(2);
		if (off + len > b->size) {
			b->data = realloc(b->data, off + len);
			b->size = (int)(off + len);
		}
		memcpy(b->data + off, d, len);
	}
	bool ok = b && d;
	free(d);
	*ret = rv_real(async_complete(ok));
}
BI(buffer_async_group_begin)
{
	UNUSED;
	in_group = true;
	group_ok = true;
	snprintf(group_dir, sizeof(group_dir), "%s", S(0));
	*ret = rv_undef();
}
BI(buffer_async_group_end)
{
	UNUSED;
	in_group = false;
	*ret = rv_real(async_complete(group_ok));
}

/* ----------------------------------------------------------------- time */

/* monotonic-enough microseconds for timers */
#ifdef PT_VITA
#include <psp2/kernel/processmgr.h>
uint64_t plat_time_us(void) { return sceKernelGetProcessTimeWide(); }
#else
uint64_t plat_time_us(void)
{
	struct timespec ts;
	timespec_get(&ts, TIME_UTC);
	return (uint64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}
#endif

BI(get_timer)
{
	UNUSED;
	*ret = rv_real((double)plat_time_us());
}

/* GameMaker datetimes count days since 1899-12-30 */
BI(date_current_datetime)
{
	UNUSED;
	*ret = rv_real((double)time(NULL) / 86400.0 + 25569.0);
}
static struct tm dt_tm(double d)
{
	time_t t = (time_t)((d - 25569.0) * 86400.0 + 0.5);
	struct tm tmv;
#ifdef _WIN32
	localtime_s(&tmv, &t);
#else
	localtime_r(&t, &tmv);
#endif
	return tmv;
}
BI(date_get_year) { UNUSED; *ret = rv_real(dt_tm(R(0)).tm_year + 1900); }
BI(date_get_month) { UNUSED; *ret = rv_real(dt_tm(R(0)).tm_mon + 1); }
BI(date_get_day) { UNUSED; *ret = rv_real(dt_tm(R(0)).tm_mday); }
BI(date_get_minute) { UNUSED; *ret = rv_real(dt_tm(R(0)).tm_min); }
BI(date_get_second) { UNUSED; *ret = rv_real(dt_tm(R(0)).tm_sec); }

BI(show_debug_message)
{
	UNUSED;
	GMString *s = rv_to_string(argc ? args[0] : rv_undef());
	fprintf(stderr, "[game] %s\n", s->text);
	static int msg_trace = -1;
	if (msg_trace < 0)
		msg_trace = getenv("PT_MSG_TRACE") != NULL;
	if (msg_trace) {   /* where each debug message comes from */
		char bt[1024];
		vm_backtrace(vm, bt, sizeof(bt));
		fprintf(stderr, "       from %s\n", bt);
	}
	rv_release(rv_strobj(s));
	*ret = rv_undef();
}

const Builtin core_builtins[] = {
	REG(abs), REG(sign), REG(floor), REG(ceil), REG(round), REG(frac), REG(sqrt), REG(sqr),
	REG(power), REG(sin), REG(cos), REG(arctan), REG(arctan2), REG(radtodeg), REG(degtorad),
	REG(min), REG(max), REG(clamp), REG(lerp), REG(median), REG(random), REG(random_range),
	REG(irandom), REG(irandom_range), REG(choose), REG(randomize), REG(point_direction),
	REG(point_distance), REG(lengthdir_x), REG(lengthdir_y), REG(angle_difference),
	REG(point_in_rectangle), REG(rectangle_in_rectangle), REG(rectangle_in_triangle),
	REG(make_color_rgb), { "make_colour_rgb", bi_make_color_rgb }, REG(make_colour_hsv),
	{ "make_color_hsv", bi_make_colour_hsv },
	REG(color_get_red), REG(color_get_green), REG(color_get_blue),
	REG(real), REG(int64), REG(bool), REG(is_undefined), REG(is_array), REG(is_string),
	REG(is_real), REG(is_struct),
	REG(string), REG(string_length), REG(string_byte_length), REG(string_copy),
	REG(string_char_at), REG(string_ord_at), REG(string_byte_at), REG(ord), REG(chr),
	REG(string_pos), REG(string_count), REG(string_replace_all), REG(string_replace),
	REG(string_hash_to_newline), REG(string_insert), REG(string_delete), REG(string_upper),
	REG(string_lower), REG(string_digits), REG(string_letters), REG(string_lettersdigits),
	REG(string_format),
	{ "@@NewGMLArray@@", bi___NewGMLArray }, REG(array_create), REG(array_length),
	{ "array_length_1d", bi_array_length }, REG(array_get), REG(array_set), REG(array_push),
	REG(array_pop), REG(array_delete), REG(array_copy), REG(array_sort),
	REG(variable_global_exists), REG(variable_global_get), REG(variable_global_set),
	REG(variable_instance_exists), REG(variable_instance_get), REG(variable_instance_set),
	{ "@@NewGMLObject@@", bi___NewGMLObject }, { "@@CopyStatic@@", bi___CopyStatic },
	{ "@@This@@", bi___This }, { "@@Other@@", bi___Other }, { "@@Global@@", bi___Global },
	{ "@@NullObject@@", bi___NullObject }, REG(method),
	REG(variable_struct_exists), REG(variable_struct_get), REG(variable_struct_set), REG(instanceof),
	REG(ds_list_create), REG(ds_list_destroy), REG(ds_list_add), REG(ds_list_size),
	REG(ds_list_empty), REG(ds_list_clear), REG(ds_list_find_value), REG(ds_list_find_index),
	REG(ds_list_set), REG(ds_list_delete), REG(ds_list_insert), REG(ds_list_copy), REG(ds_list_shuffle),
	REG(ds_map_create), REG(ds_map_destroy), REG(ds_map_set), { "ds_map_replace", bi_ds_map_set },
	REG(ds_map_add), REG(ds_map_find_value), REG(ds_map_exists), REG(ds_map_delete),
	REG(ds_map_size), REG(ds_map_empty), REG(ds_map_find_first), REG(ds_map_find_next),
	REG(ds_queue_create), REG(ds_queue_destroy), REG(ds_queue_enqueue), REG(ds_queue_dequeue),
	REG(ds_queue_head), REG(ds_queue_size), REG(ds_queue_empty), REG(ds_queue_clear),
	REG(ds_stack_create), REG(ds_stack_destroy), REG(ds_stack_push), REG(ds_stack_pop),
	REG(ds_stack_size), REG(ds_stack_empty), REG(ds_stack_clear),
	REG(ds_grid_create), REG(ds_grid_get), REG(ds_grid_set), REG(ds_grid_add), REG(ds_grid_clear),
	REG(ds_grid_width), REG(ds_grid_height), REG(ds_grid_value_x), REG(ds_grid_value_y), REG(ds_exists),
	REG(json_parse), REG(json_stringify),
	REG(file_exists), REG(file_delete), REG(file_find_first), REG(file_find_next), REG(file_find_close), REG(string_split),
	REG(file_text_open_read), REG(file_text_eof), REG(file_text_read_string), REG(file_text_readln),
	REG(file_text_close),
	REG(ini_open), REG(ini_open_from_string), REG(ini_close), REG(ini_read_real), REG(ini_read_string),
	REG(ini_write_real), REG(ini_write_string), REG(ini_section_exists), REG(ini_section_delete),
	REG(buffer_create), REG(buffer_delete), REG(buffer_get_size), REG(buffer_tell),
	REG(buffer_get_address), REG(buffer_seek), REG(buffer_resize), REG(buffer_write), REG(buffer_poke),
	REG(buffer_fill), REG(buffer_read), REG(buffer_copy), REG(buffer_save), REG(buffer_load),
	REG(buffer_save_async), REG(buffer_load_async), REG(buffer_async_group_begin),
	REG(buffer_async_group_end),
	REG(get_timer), REG(date_current_datetime), REG(date_get_year), REG(date_get_month),
	REG(date_get_day), REG(date_get_minute), REG(date_get_second), REG(show_debug_message),
	{ NULL, NULL }
};
