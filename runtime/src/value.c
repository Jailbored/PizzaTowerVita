/* Values: strings, arrays, structs and conversions between them. */
#include "gm.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef PT_POISON
/* test build ("build.py poison"): freed values are overwritten, so using one after its release
 * fails on the PC too and not only on the console */
#include <malloc.h>
static void poison_free(void *p)
{
	/* (volatile: the compiler drops a plain memset before free) */
	volatile unsigned char *b = p;
	for (size_t i = 0, n = p ? _msize(p) : 0; i < n; i++)
		b[i] = 0xDD;
	free(p);
}
#define free poison_free
#endif

#define GM_EPSILON 0.00001

/* ------------------------------------------------------------- strings */

GMString *str_new(const char *s, int len)
{
	GMString *g = malloc(sizeof(GMString) + len + 1);
	g->refs = 1;
	g->len = len;
	g->ascii = -1;
	g->ci = g->bi = 0;
	if (s)
		memcpy(g->text, s, len);
	g->text[len] = 0;
	return g;
}

GMString *str_from(const char *s)
{
	return str_new(s, (int)strlen(s));
}

/* ------------------------------------------------------- refcounting */


static void arr_free(GMArray *a)
{
	for (int i = 0; i < a->len; i++)
		rv_release(a->items[i]);
	free(a->items);
	free(a);
}

void obj_release(GMObject *o)
{
	if (!o || --o->refs > 0)
		return;
	/* Instances are owned by the instance list; it frees them on its own. */
	if (o->type == OBJ_INSTANCE) {
		o->refs = 0;
		return;
	}
	vm_map_free(&o->vars);
	if (o->type == OBJ_METHOD)
		rv_release(((Method *)o)->self);
	free(o);
}

void rv_release_slow(RValue v)
{
	switch (v.kind) {
	case VT_STRING:
		if (v.s && --v.s->refs <= 0)
			free(v.s);
		break;
	case VT_ARRAY:
		if (v.a && --v.a->refs <= 0)
			arr_free(v.a);
		break;
	case VT_OBJECT:
		obj_release(v.o);
		break;
	}
}

/* ------------------------------------------------------ constructors */

RValue rv_str(const char *s) { return rv_strobj(str_from(s)); }
RValue rv_strn(const char *s, int len) { return rv_strobj(str_new(s, len)); }

RValue rv_obj(GMObject *o)
{
	if (!o)
		return rv_undef();
	RValue v = {0};
	v.o = o;
	v.kind = VT_OBJECT;
	o->refs++;
	return v;
}


/* ------------------------------------------------------- conversions */


bool rv_is_string(RValue v)
{
	return v.kind == VT_STRING;
}

double rv_to_real_slow(RValue v)
{
	switch (v.kind) {
	case VT_REAL: case VT_BOOL: return v.r;
	case VT_INT32: return v.i32;
	case VT_INT64: return (double)v.i64;
	case VT_STRING: return v.s ? atof(v.s->text) : 0;
	case VT_OBJECT:
		if (v.o && v.o->type == OBJ_INSTANCE)
			return ((Instance *)v.o)->id;
		return 0;
	case VT_PTR: return (double)(intptr_t)v.p;
	default: return 0;
	}
}

int64_t rv_to_int_slow(RValue v)
{
	switch (v.kind) {
	case VT_INT32: return v.i32;
	case VT_INT64: return v.i64;
	default: {
		double d = rv_to_real(v);
		/* GameMaker rounds to nearest when it needs an integer. */
		return gm_llround(d);
	}
	}
}


const char *rv_kind_name(RValue v)
{
	switch (v.kind) {
	case VT_REAL: return "number";
	case VT_STRING: return "string";
	case VT_ARRAY: return "array";
	case VT_PTR: return "ptr";
	case VT_UNDEFINED: return "undefined";
	case VT_OBJECT:
		if (v.o && v.o->type == OBJ_METHOD)
			return "method";
		return "struct";
	case VT_INT32: return "int32";
	case VT_INT64: return "int64";
	case VT_BOOL: return "bool";
	default: return "unknown";
	}
}

static void real_to_text(double d, char *buf, size_t n)
{
	if (isnan(d)) { snprintf(buf, n, "NaN"); return; }
	if (isinf(d)) { snprintf(buf, n, d < 0 ? "-inf" : "inf"); return; }
	if (d == floor(d) && fabs(d) < 1e15) {
		snprintf(buf, n, "%.0f", d);
		if (strcmp(buf, "-0") == 0)
			snprintf(buf, n, "0");
		return;
	}
	snprintf(buf, n, "%.2f", d);
	/* trim trailing zeros like GameMaker does ("1.50" -> "1.5") */
	char *dot = strchr(buf, '.');
	if (dot) {
		char *e = buf + strlen(buf) - 1;
		while (e > dot && *e == '0')
			*e-- = 0;
		if (e == dot)
			*e = 0;
	}
}

GMString *rv_to_string(RValue v)
{
	char buf[64];
	switch (v.kind) {
	case VT_STRING:
		v.s->refs++;
		return v.s;
	case VT_REAL:
		real_to_text(v.r, buf, sizeof(buf));
		return str_from(buf);
	case VT_BOOL:
		return str_from(v.r > 0.5 ? "true" : "false");
	case VT_INT32:
		snprintf(buf, sizeof(buf), "%d", v.i32);
		return str_from(buf);
	case VT_INT64:
		snprintf(buf, sizeof(buf), "%lld", (long long)v.i64);
		return str_from(buf);
	case VT_UNDEFINED:
		return str_from("undefined");
	case VT_PTR:
		snprintf(buf, sizeof(buf), "%p", v.p);
		return str_from(buf);
	case VT_ARRAY: {
		/* "[ 1,2,3 ]" like GameMaker */
		int cap = 64, len = 0;
		char *out = malloc(cap);
		out[len++] = '[';
		out[len++] = ' ';
		for (int i = 0; i < v.a->len; i++) {
			GMString *e = rv_to_string(v.a->items[i]);
			while (len + e->len + 4 >= cap)
				out = realloc(out, cap *= 2);
			if (i)
				out[len++] = ',';
			memcpy(out + len, e->text, e->len);
			len += e->len;
			rv_release(rv_strobj(e));
		}
		out[len++] = ' ';
		out[len++] = ']';
		GMString *s = str_new(out, len);
		free(out);
		return s;
	}
	case VT_OBJECT:
		if (v.o && v.o->type == OBJ_INSTANCE) {
			snprintf(buf, sizeof(buf), "%d", ((Instance *)v.o)->id);
			return str_from(buf);
		}
		if (v.o && v.o->type == OBJ_METHOD)
			return str_from("function");
		return str_from("{ }");
	default:
		return str_from("?");
	}
}

/* ------------------------------------------------------- comparisons */

int rv_compare(RValue a, RValue b, bool *ok)
{
	*ok = true;
	if (rv_is_number(a) && rv_is_number(b)) {
		if ((a.kind == VT_INT64 || a.kind == VT_INT32) && (b.kind == VT_INT64 || b.kind == VT_INT32)) {
			int64_t x = rv_to_int(a), y = rv_to_int(b);
			return x < y ? -1 : x > y;
		}
		double x = rv_to_real(a), y = rv_to_real(b);
		if (fabs(x - y) <= GM_EPSILON)
			return 0;
		return x < y ? -1 : 1;
	}
	if (a.kind == VT_STRING && b.kind == VT_STRING) {
		int c = strcmp(a.s->text, b.s->text);
		return c < 0 ? -1 : c > 0;
	}
	if (a.kind == VT_UNDEFINED || b.kind == VT_UNDEFINED)
		return a.kind == b.kind ? 0 : 1;
	if (a.kind == VT_OBJECT && rv_is_number(b) && a.o && a.o->type == OBJ_INSTANCE)
		return rv_compare(rv_real(((Instance *)a.o)->id), b, ok);
	if (b.kind == VT_OBJECT && rv_is_number(a) && b.o && b.o->type == OBJ_INSTANCE)
		return rv_compare(a, rv_real(((Instance *)b.o)->id), ok);
	if (a.kind == b.kind && (a.kind == VT_ARRAY || a.kind == VT_OBJECT || a.kind == VT_PTR))
		return a.p == b.p ? 0 : 1;
	*ok = false;
	return 1;
}

bool rv_equal(RValue a, RValue b)
{
	bool ok;
	return rv_compare(a, b, &ok) == 0 && ok;
}

/* ------------------------------------------------------------ arrays */

GMArray *arr_new(int len)
{
	GMArray *a = calloc(1, sizeof(GMArray));
	a->refs = 1;
	a->cap = len > 4 ? len : 4;
	a->items = calloc(a->cap, sizeof(RValue));
	for (int i = 0; i < a->cap; i++)
		a->items[i].kind = VT_REAL;   /* new elements read as 0 */
	a->len = len;
	return a;
}

RValue arr_get(GMArray *a, int64_t i)
{
	if (!a || i < 0 || i >= a->len)
		return rv_undef();
	return a->items[i];
}

void arr_set(GMArray *a, int64_t i, RValue v)
{
	if (i < 0) {
		rv_release(v);
		return;
	}
	if (i >= a->cap) {
		int ncap = a->cap;
		while (ncap <= i)
			ncap *= 2;
		a->items = realloc(a->items, ncap * sizeof(RValue));
		for (int k = a->cap; k < ncap; k++) {
			memset(&a->items[k], 0, sizeof(RValue));
			a->items[k].kind = VT_REAL;
		}
		a->cap = ncap;
	}
	if (i >= a->len)
		a->len = (int)i + 1;
	rv_release(a->items[i]);
	a->items[i] = v;
}

/* -------------------------------------------------------- variable maps */

void vm_init_map(VarMap *m)
{
	memset(m, 0, sizeof(*m));
}

static void map_grow(VarMap *m)
{
	int ncap = m->cap ? m->cap * 2 : 8;
	int32_t *ok = m->keys;
	RValue *ov = m->vals;
	int ocap = m->cap;
	m->keys = malloc(ncap * sizeof(int32_t));
	m->vals = malloc(ncap * sizeof(RValue));
	for (int i = 0; i < ncap; i++)
		m->keys[i] = -1;
	m->cap = ncap;
	m->count = 0;
	for (int i = 0; i < ocap; i++) {
		if (ok[i] >= 0) {
			uint32_t h = ((uint32_t)ok[i] * 2654435761u) & (ncap - 1);
			while (m->keys[h] >= 0)
				h = (h + 1) & (ncap - 1);
			m->keys[h] = ok[i];
			m->vals[h] = ov[i];
			m->count++;
		}
	}
	free(ok);
	free(ov);
}

RValue *vm_map_get(VarMap *m, int32_t key)
{
	if (!m->cap)
		return NULL;
	uint32_t h = ((uint32_t)key * 2654435761u) & (m->cap - 1);
	while (m->keys[h] != -1) {
		if (m->keys[h] == key)
			return &m->vals[h];
		h = (h + 1) & (m->cap - 1);
	}
	return NULL;
}

void vm_map_set(VarMap *m, int32_t key, RValue v)
{
	RValue *slot = vm_map_get(m, key);
	if (slot) {
		rv_release(*slot);
		*slot = v;
		return;
	}
	if ((m->count + 1) * 4 >= m->cap * 3)
		map_grow(m);
	uint32_t h = ((uint32_t)key * 2654435761u) & (m->cap - 1);
	while (m->keys[h] >= 0)
		h = (h + 1) & (m->cap - 1);
	m->keys[h] = key;
	m->vals[h] = v;
	m->count++;
}

bool vm_map_remove(VarMap *m, int32_t key)
{
	RValue *slot = vm_map_get(m, key);
	if (!slot)
		return false;
	/* rebuild without the key: removals are rare */
	int idx = (int)(slot - m->vals);
	rv_release(*slot);
	m->keys[idx] = -2;   /* tombstone placeholder, rebuilt below */
	int ocap = m->cap;
	int32_t *ok = m->keys;
	RValue *ov = m->vals;
	m->keys = NULL; m->vals = NULL; m->cap = 0; m->count = 0;
	for (int i = 0; i < ocap; i++)
		if (ok[i] >= 0)
			vm_map_set(m, ok[i], ov[i]);
	free(ok);
	free(ov);
	return true;
}

void vm_map_free(VarMap *m)
{
	for (int i = 0; i < m->cap; i++)
		if (m->keys[i] >= 0)
			rv_release(m->vals[i]);
	free(m->keys);
	free(m->vals);
	memset(m, 0, sizeof(*m));
}

GMObject *struct_new(void)
{
	GMObject *o = calloc(1, sizeof(GMObject));
	o->refs = 1;
	o->type = OBJ_STRUCT;
	o->ctor = -1;
	return o;
}
