/* Builds pt.snd from the game's FMOD banks: a port of runtime/sndconv.py and runtime/fmodbank.py,
 * which explain the format and the reasons. Keep them in step: the result must be the same, byte
 * for byte (tests/run.py compares them).
 *
 * The converter runs once, so it never frees its tables. Order matters everywhere: the maps keep
 * the order their keys were added in, as Python's dicts do. */
#include "sound.h"

#include <setjmp.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NONE 0xFFFFFFFFu
#define SND_VERSION 1
#define SEEK_STEP 4096
#define RESIDENT_MAX (256 * 1024)

static jmp_buf out_of_here;
static char *why;
static size_t why_n;

static _Noreturn void fail(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(why, why_n, fmt, ap);
	va_end(ap);
	longjmp(out_of_here, 1);
}
static void *more(void *p, size_t n)
{
	p = realloc(p, n ? n : 1);
	if (!p)
		fail("The computer is out of memory.");
	return p;
}
static void *zeroed(size_t n) { return memset(more(NULL, n), 0, n); }
static _Noreturn void damaged(void) { fail("The game's sound files are damaged. Let Steam verify the game's files, then try again."); }
static _Noreturn void bad_info(void) { fail("files/sound.txt is damaged. Unpack the builder again."); }

/* ---------------------------------------------------------------------------- reading */

typedef struct { const uint8_t *p; size_t n; } Span;

static const uint8_t *need(Span s, size_t at, size_t n)
{
	if (at > s.n || n > s.n - at)
		damaged();
	return s.p + at;
}
static uint16_t u16at(Span s, size_t o) { const uint8_t *p = need(s, o, 2); return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t u32at(Span s, size_t o)
{
	const uint8_t *p = need(s, o, 4);
	return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
static float f32at(Span s, size_t o) { uint32_t u = u32at(s, o); float f; memcpy(&f, &u, 4); return f; }
static uint32_t f2u(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static Span part(Span s, size_t o, size_t n) { return (Span){ need(s, o, n), n }; }
static Span from(Span s, size_t o) { return (Span){ need(s, o, 0), s.n - o }; }

typedef struct { Span s; size_t o; } Reader;
static Reader reader(Span s) { return (Reader){ s, 0 }; }
static uint8_t r_u8(Reader *r) { return *need(r->s, r->o++, 1); }
static uint16_t r_u16(Reader *r) { r->o += 2; return u16at(r->s, r->o - 2); }
static uint32_t r_u32(Reader *r) { r->o += 4; return u32at(r->s, r->o - 4); }
static float r_f32(Reader *r) { r->o += 4; return f32at(r->s, r->o - 4); }
static Span r_raw(Reader *r, size_t n) { Span s = part(r->s, r->o, n); r->o += n; return s; }
static Span r_rest(Reader *r) { return from(r->s, r->o); }
static size_t r_left(const Reader *r) { return r->s.n - r->o; }

typedef struct { uint8_t b[16]; } Guid;
static Guid guid_at(Span s, size_t o) { Guid g; memcpy(g.b, need(s, o, 16), 16); return g; }
static Guid r_guid(Reader *r) { r->o += 16; return guid_at(r->s, r->o - 16); }
static bool same(Guid a, Guid b) { return memcmp(a.b, b.b, 16) == 0; }

/* FMOD's array encoding: a list of element bodies */
typedef struct { Span *v; int n; } Spans;
static Spans r_array(Reader *r)
{
	uint16_t v = r_u16(r);
	Spans a = { NULL, v >> 1 };
	a.v = zeroed((size_t)a.n * sizeof *a.v);
	uint16_t size = v & 1 && a.n ? r_u16(r) : 0;
	for (int i = 0; i < a.n; i++)
		a.v[i] = r_raw(r, v & 1 ? size : r_u16(r));
	return a;
}
static Guid *r_guids(Reader *r, int *n)
{
	Spans a = r_array(r);
	Guid *g = zeroed((size_t)a.n * sizeof *g);
	for (int i = 0; i < a.n; i++)
		g[i] = guid_at(a.v[i], 0);
	*n = a.n;
	return g;
}

/* ---------------------------------------------------------------------------- tables */

/* rows of 32-bit words; floats go in as their bits (f2u) */
typedef struct { uint32_t *v; int words, cap, width; } Table;
static void put(Table *t, uint32_t w)
{
	if (t->words == t->cap)
		t->v = more(t->v, (size_t)(t->cap = t->cap ? t->cap * 2 : 256) * 4);
	t->v[t->words++] = w;
}
static uint32_t rows(const Table *t) { return (uint32_t)(t->words / t->width); }
static uint32_t add_row(Table *t, const uint32_t *v, int n)
{
	if (n != t->width)
		fail("internal error: a table row of %d words", n);
	for (int i = 0; i < n; i++)
		put(t, v[i]);
	return rows(t) - 1;
}
#define ADD(t, ...) add_row(&(t), (const uint32_t[]){ __VA_ARGS__ }, (int)(sizeof((const uint32_t[]){ __VA_ARGS__ }) / 4))

/* GUID -> value, in the order the keys came; a key set again keeps its place */
typedef struct { Guid *key; void **val; int n, cap, *hash, nhash; } Map;
static uint32_t guid_hash(Guid g)
{
	uint32_t h = 2166136261u;
	for (int i = 0; i < 16; i++)
		h = (h ^ g.b[i]) * 16777619u;
	return h;
}
static int map_find(const Map *m, Guid g)
{
	if (!m->nhash)
		return -1;
	for (uint32_t h = guid_hash(g);; h++) {
		int i = m->hash[h & (uint32_t)(m->nhash - 1)] - 1;
		if (i < 0 || same(m->key[i], g))
			return i;
	}
}
static void map_link(Map *m, int i)
{
	uint32_t h = guid_hash(m->key[i]);
	while (m->hash[h & (uint32_t)(m->nhash - 1)])
		h++;
	m->hash[h & (uint32_t)(m->nhash - 1)] = i + 1;
}
static void map_set(Map *m, Guid g, void *val)
{
	int i = map_find(m, g);
	if (i >= 0) {
		m->val[i] = val;
		return;
	}
	if (m->n == m->cap) {
		m->cap = m->cap ? m->cap * 2 : 64;
		m->key = more(m->key, (size_t)m->cap * sizeof *m->key);
		m->val = more(m->val, (size_t)m->cap * sizeof *m->val);
		free(m->hash);
		m->nhash = m->cap * 4;
		m->hash = zeroed((size_t)m->nhash * sizeof *m->hash);
		for (int k = 0; k < m->n; k++)
			map_link(m, k);
	}
	m->key[m->n] = g;
	m->val[m->n] = val;
	map_link(m, m->n++);
}
static void *map_get(const Map *m, Guid g) { int i = map_find(m, g); return i < 0 ? NULL : m->val[i]; }
static bool map_has(const Map *m, Guid g) { return map_find(m, g) >= 0; }

/* GUID -> number */
static void num_set(Map *m, Guid g, uint32_t v)
{
	uint32_t *p = more(NULL, sizeof *p);
	*p = v;
	map_set(m, g, p);
}
static uint32_t num_get(const Map *m, Guid g, uint32_t none) { const uint32_t *p = map_get(m, g); return p ? *p : none; }

/* ---------------------------------------------------------------------------- banks */

typedef struct Node Node;
typedef struct { Node *v; int n, cap; } Nodes;
struct Node { char id[4]; bool list; Span body; Nodes kids; };   /* a chunk, or a LIST of them */

static Nodes walk(Span d, size_t off, size_t end)
{
	Nodes l = { NULL, 0, 0 };
	while (off + 8 <= end) {
		size_t size = u32at(d, off + 4), body = off + 8;
		Node x;
		memset(&x, 0, sizeof x);
		memcpy(x.id, need(d, off, 4), 4);
		x.body = part(d, body, size);
		if (memcmp(x.id, "RIFF", 4) == 0 || memcmp(x.id, "LIST", 4) == 0) {
			memcpy(x.id, need(x.body, 0, 4), 4);
			x.list = true;
			x.kids = walk(d, body + 4, body + size);
			x.body.n = 0;
		}
		if (l.n == l.cap)
			l.v = more(l.v, (size_t)(l.cap = l.cap ? l.cap * 2 : 4) * sizeof *l.v);
		l.v[l.n++] = x;
		off = body + size + (size & 1);
	}
	return l;
}
static bool is(const Node *x, const char *id) { return memcmp(x->id, id, 4) == 0; }

typedef struct { Span d; Nodes proj; } Bank;   /* proj: what is in the PROJ list */

/* the LIST called list inside PROJ */
static const Nodes *list_of(const Bank *b, const char *list)
{
	static const Nodes none;
	const Nodes *r = &none;
	for (int i = 0; i < b->proj.n; i++)
		if (b->proj.v[i].list && is(&b->proj.v[i], list))
			r = &b->proj.v[i].kids;
	return r;
}

/* the next object (a LIST called id) after position *i, or NULL */
static const Nodes *next_object(const Nodes *l, const char *id, int *i)
{
	while (*i < l->n) {
		const Node *x = &l->v[(*i)++];
		if (x->list && is(x, id))
			return &x->kids;
	}
	return NULL;
}
/* the same for a plain chunk */
static const Span *next_plain(const Nodes *l, const char *id, int *i)
{
	while (*i < l->n) {
		const Node *x = &l->v[(*i)++];
		if (!x->list && is(x, id))
			return &x->body;
	}
	return NULL;
}
#define OBJECTS(o, list, id) (const Nodes *l_ = list_of(bk, list), *o; l_; l_ = NULL) for (int i_ = 0; (o = next_object(l_, id, &i_));)
#define PLAIN(b, list, id) (const Nodes *l_ = list_of(bk, list); l_; l_ = NULL) for (int i_ = 0; (b = next_plain(l_, id, &i_));)

static Span chunk(const Nodes *o, const char *id)
{
	for (int i = 0; i < o->n; i++)
		if (is(&o->v[i], id) && !o->v[i].list)
			return o->v[i].body;
	damaged();
}

typedef struct { uint32_t id; Span body; } Prop;
typedef struct { Prop *v; int n; } Props;
static Props props_of(const Nodes *o)
{
	Props r = { NULL, 0 };
	for (int i = 0; i < o->n; i++) {
		if (!o->v[i].list || !is(&o->v[i], "PRPS"))
			continue;
		for (int k = 0; k < o->v[i].kids.n; k++) {
			const Node *x = &o->v[i].kids.v[k];
			if (!is(x, "PROP") || x->list)
				continue;
			r.v = more(r.v, (size_t)(r.n + 1) * sizeof *r.v);
			r.v[r.n++] = (Prop){ u32at(x->body, 0), from(x->body, 8) };
		}
	}
	return r;
}

typedef struct { uint32_t op; Guid param; float lo, hi; } Cond;
typedef struct { Guid dest; uint32_t a, b, flags, fade; float probability; Cond *cond; int ncond; Span trtl; } Tran;
typedef struct { Guid timeline, ibus, mbus; Span rest; } Event;
typedef struct { Guid g; uint32_t at, len; } Placed;
typedef struct { Guid g; uint32_t pos, len; Span name; } Marker;
typedef struct { Placed *inst; int ninst; Spans a2; Marker *mark; int nmark; Guid *tran; int ntran; Spans ctro; } Timeline;
enum { WAVE, MULTI, SILENCE, EVENT, KINDS };
typedef struct {
	int kind;
	Guid wav, bus;
	uint32_t mode, f102, f114, i24;
	float volume, pitch;
	Placed *entry;    /* MULTI: g and, in at, the bits of its weight */
	int nentry;
	Span body;
	Props props;
} Inst;
typedef struct { Span name; float min, max, def; Span rest; } Param;
typedef struct { int kind; bool has_parent; Guid parent; Guid *fx; int nfx; float volume; Props props; } Bus;
typedef struct { uint32_t type, flag; double *v; bool *blob; int n; Props props; } Effect;
typedef struct { float x, y, sh; } Point;
typedef struct { Point *v; int n; } Points;
typedef struct { Guid target; uint32_t prop, kind; float a, amount; Span rest; } Modu;
typedef struct { int bank; uint32_t subsound; Span raw; } Wav;

/* everything in the three banks, by GUID. ctrl_param: controller -> the parameter that drives it */
static struct {
	Map event, timeline, inst[KINDS], param, ctrl_param, bus, effect, ctrl, curve, map, modu, wav, tran;
} T;

static Guid parse_tran(const Nodes *o)
{
	Tran *t = zeroed(sizeof *t);
	for (int i = 0; i < o->n; i++)
		if (is(&o->v[i], "TRTL"))
			t->trtl = o->v[i].body;
	Reader r = reader(chunk(o, "TRNB"));
	Guid guid = r_guid(&r);
	t->dest = r_guid(&r);
	t->a = r_u32(&r);
	t->b = r_u32(&r);
	uint32_t cond_len = r_u32(&r);
	Reader c = reader(r_raw(&r, cond_len));
	uint32_t op = 0;   /* 0 first, 1 and, 2 or */
	while (r_left(&c) >= 4) {
		uint32_t tok = r_u32(&c);
		if (tok == 0x11) {
			Cond x;
			x.op = op;
			x.param = r_guid(&c);
			r_u32(&c);
			x.lo = r_f32(&c);
			x.hi = r_f32(&c);
			t->cond = more(t->cond, (size_t)(t->ncond + 1) * sizeof *t->cond);
			t->cond[t->ncond++] = x;
			op = 0;
		} else if ((tok & 0xFF) == 0x02) {
			op = (tok >> 8 & 0xFF) == 0x11 ? 2 : 1;
		} else if (tok != 0x30) {
			damaged();
		}
	}
	r_u32(&r);
	r_u32(&r);
	t->probability = r_f32(&r);
	t->flags = r_u32(&r);
	t->fade = t->trtl.n >= 4 ? u32at(t->trtl, 0) : 0;
	map_set(&T.tran, guid, t);
	return guid;
}

static void common(const Nodes *o, Inst *x)
{
	Span b = chunk(o, "INST");
	x->volume = f32at(b, 16);
	x->pitch = f32at(b, 20);
	x->i24 = u32at(b, 24);
	x->bus = guid_at(b, 86);
	x->f102 = u32at(b, 102);
	x->f114 = u32at(b, 114);
	x->props = props_of(o);
}

static void parse_timeline(const Nodes *o)
{
	Reader r = reader(chunk(o, "TLNB"));
	Timeline *t = zeroed(sizeof *t);
	Guid g = r_guid(&r);
	r_array(&r);
	Spans a = r_array(&r);
	t->ninst = a.n;
	t->inst = zeroed((size_t)a.n * sizeof *t->inst);
	for (int i = 0; i < a.n; i++)
		t->inst[i] = (Placed){ guid_at(a.v[i], 0), u32at(a.v[i], 16), u32at(a.v[i], 20) };
	t->a2 = r_array(&r);
	a = r_array(&r);
	t->nmark = a.n;
	t->mark = zeroed((size_t)a.n * sizeof *t->mark);
	for (int i = 0; i < a.n; i++) {
		Reader q = reader(a.v[i]);
		Marker *m = &t->mark[i];
		m->g = r_guid(&q);
		m->pos = r_u32(&q);
		uint16_t len = r_u16(&q);
		m->name = r_raw(&q, len);
		m->len = r_u32(&q);
	}
	for (int i = 0; i < o->n; i++) {
		const Node *x = &o->v[i];
		if (is(x, "TRNS"))
			for (int k = 0; k < x->kids.n; k++)
				if (is(&x->kids.v[k], "TRAN")) {
					Guid tg = parse_tran(&x->kids.v[k].kids);
					t->tran = more(t->tran, (size_t)(t->ntran + 1) * sizeof *t->tran);
					t->tran[t->ntran++] = tg;
				}
		if (is(x, "CTRO")) {
			t->ctro.v = more(t->ctro.v, (size_t)(t->ctro.n + 1) * sizeof *t->ctro.v);
			t->ctro.v[t->ctro.n++] = x->body;
		}
	}
	map_set(&T.timeline, g, t);
}

static void parse_effect(const Nodes *o)
{
	Span b = chunk(o, "BEFB");
	Reader r = reader(chunk(o, "PMEF"));
	Effect *e = zeroed(sizeof *e);
	e->type = u32at(b, 16);
	e->flag = b.n > 20 ? b.p[20] : 0;
	uint32_t n = r_u32(&r);
	if (n > 4096)
		damaged();
	e->n = (int)n;
	e->v = zeroed(n * sizeof *e->v);
	e->blob = zeroed(n * sizeof *e->blob);
	for (uint32_t i = 0; i < n; i++)
		switch (r_u32(&r)) {
		case 0: e->v[i] = r_f32(&r); break;
		case 1: e->v[i] = (int32_t)r_u32(&r); break;
		case 2: e->v[i] = r_u8(&r) ? 1 : 0; break;
		case 3: {
			uint16_t len = r_u16(&r);
			r_raw(&r, len);
			e->blob[i] = true;
			break;
		}
		default: damaged();
		}
	if (r_left(&r) != 1)
		damaged();
	e->props = props_of(o);
	map_set(&T.effect, guid_at(b, 0), e);
}

static void parse_bank(const Bank *bk, int nbank)
{
	const Span *p;
	for OBJECTS(o, "EVTS", "EVNT") {
		Span b = chunk(o, "EVTB");
		Event *e = zeroed(sizeof *e);
		e->timeline = guid_at(b, 32);
		e->ibus = guid_at(b, 48);
		e->mbus = guid_at(b, 64);
		e->rest = from(b, 84);
		map_set(&T.event, guid_at(b, 0), e);
	}
	for OBJECTS(o, "TLNS", "TMLN")
		parse_timeline(o);
	for OBJECTS(o, "WAIS", "WAIT") {
		Span b = chunk(o, "WAIB");
		Inst *x = zeroed(sizeof *x);
		x->kind = WAVE;
		x->wav = guid_at(b, 16);
		common(o, x);
		map_set(&T.inst[WAVE], guid_at(b, 0), x);
	}
	for OBJECTS(o, "MUIS", "MUIT") {
		Reader r = reader(chunk(o, "PLST"));
		Inst *x = zeroed(sizeof *x);
		x->kind = MULTI;
		x->mode = r_u32(&r);
		r_u32(&r);
		Spans a = r_array(&r);
		x->nentry = a.n;
		x->entry = zeroed((size_t)a.n * sizeof *x->entry);
		for (int i = 0; i < a.n; i++)
			x->entry[i] = (Placed){ guid_at(a.v[i], 0), u32at(a.v[i], 16), 0 };
		common(o, x);
		map_set(&T.inst[MULTI], guid_at(chunk(o, "MUIB"), 0), x);
	}
	for (int kind = SILENCE; kind <= EVENT; kind++)
		for OBJECTS(o, kind == SILENCE ? "SLNS" : "EVIS", kind == SILENCE ? "SLNI" : "EVIT") {
			int i = 0;
			while (i < o->n && (is(&o->v[i], "INST") || is(&o->v[i], "PRPS")))
				i++;
			if (i == o->n)
				damaged();
			Inst *x = zeroed(sizeof *x);
			x->kind = kind;
			x->body = from(o->v[i].body, 16);
			common(o, x);
			map_set(&T.inst[kind], guid_at(o->v[i].body, 0), x);
		}
	for OBJECTS(o, "PRMS", "PARM") {
		Reader r = reader(chunk(o, "PRMB"));
		Param *x = zeroed(sizeof *x);
		Guid g = r_guid(&r);
		r_u32(&r);
		r_u32(&r);
		uint16_t len = r_u16(&r);
		x->name = r_raw(&r, len);
		while (x->name.n && !x->name.p[x->name.n - 1])
			x->name.n--;
		x->min = r_f32(&r);
		x->max = r_f32(&r);
		x->def = r_f32(&r);
		x->rest = r_rest(&r);
		map_set(&T.param, g, x);
	}
	for OBJECTS(o, "PMLS", "PMLO") {
		Guid *param = more(NULL, sizeof *param);
		*param = guid_at(chunk(o, "PMLB"), 16);
		for (int i = 0; i < o->n; i++) {
			if (!is(&o->v[i], "CTRO"))
				continue;
			Reader r = reader(o->v[i].body);
			int n;
			Guid *g = r_guids(&r, &n);
			for (int k = 0; k < n; k++)
				map_set(&T.ctrl_param, g[k], param);
		}
	}
	static const char *const bus[4][3] = { { "GBSS", "GBUS", "GBSB" }, { "MBSS", "MBUS", "MBSB" },
	                                       { "IBSS", "IBUS", "IBSB" }, { "RBSS", "RBUS", "RBSB" } };
	for (int kind = 0; kind < 4; kind++)
		for OBJECTS(o, bus[kind][0], bus[kind][1]) {
			Span hb = chunk(o, bus[kind][2]);
			Reader r = reader(chunk(o, "BUS "));
			Bus *u = zeroed(sizeof *u);
			u->kind = kind;
			u->has_parent = kind == 0 || kind == 2;
			if (u->has_parent)
				u->parent = guid_at(hb, 18);
			r_u32(&r);
			r_u32(&r);
			r_array(&r);
			u->fx = r_guids(&r, &u->nfx);
			r_u16(&r);
			u->volume = r_f32(&r);
			u->props = props_of(o);
			map_set(&T.bus, guid_at(hb, 0), u);
		}
	for OBJECTS(o, "BEFX", "BEFF")
		parse_effect(o);
	for PLAIN(p, "CTRS", "CTRL") {
		Guid *curve = more(NULL, sizeof *curve);
		*curve = guid_at(*p, 32);
		map_set(&T.ctrl, guid_at(*p, 0), curve);
	}
	for PLAIN(p, "CRVS", "CURV") {
		Reader r = reader(*p);
		Guid g = r_guid(&r);
		r_guid(&r);
		r_u16(&r);
		uint16_t es = r_u16(&r);
		if (es < 12)
			damaged();
		Points *x = zeroed(sizeof *x);
		x->v = zeroed((r_left(&r) / es + 1) * sizeof *x->v);
		while (r_left(&r) >= es) {
			Span q = r_raw(&r, es);
			x->v[x->n++] = (Point){ f32at(q, 0), f32at(q, 4), f32at(q, 8) };
		}
		map_set(&T.curve, g, x);
	}
	for PLAIN(p, "MPGS", "MAP ") {
		Reader r = reader(*p);
		Guid g = r_guid(&r);
		Spans a = r_array(&r);
		Points *x = zeroed(sizeof *x);
		x->v = zeroed((size_t)a.n * sizeof *x->v);
		for (; x->n < a.n; x->n++)
			x->v[x->n] = (Point){ f32at(a.v[x->n], 0), f32at(a.v[x->n], 4), 0 };
		map_set(&T.map, g, x);
	}
	for OBJECTS(o, "MODS", "MODU") {
		Reader r = reader(chunk(o, "MODB"));
		Modu *m = zeroed(sizeof *m);
		Guid g = r_guid(&r);
		r_u16(&r);
		m->target = r_guid(&r);
		m->prop = r_u32(&r);
		m->kind = r_u32(&r);
		m->a = r_f32(&r);
		m->amount = r_f32(&r);
		m->rest = r_rest(&r);
		map_set(&T.modu, g, m);
	}
	for PLAIN(p, "WAVS", "WAV ") {
		Wav *w = zeroed(sizeof *w);
		w->bank = nbank;
		w->subsound = u16at(*p, 22);
		w->raw = from(*p, 16);
		map_set(&T.wav, guid_at(*p, 0), w);
	}
}

/* the sounds of the FSB5 inside a bank */
typedef struct { uint32_t channels, frames, freq, crc; bool has_crc; uint64_t offset, start, size; } Sub;
typedef struct { Sub *v; uint32_t n; } Subs;

static Subs fsb_info(Span d)
{
	Subs r = { NULL, 0 };
	size_t i = 0;
	for (;; i++) {
		const uint8_t *p = i + 24 < d.n ? memchr(d.p + i, 'F', d.n - 24 - i) : NULL;
		if (!p)
			return r;
		i = (size_t)(p - d.p);
		if (memcmp(p, "FSB5", 4) == 0)
			break;
	}
	uint32_t ver = u32at(d, i + 4), ns = u32at(d, i + 8), sh = u32at(d, i + 12), nm = u32at(d, i + 16), dat = u32at(d, i + 20);
	size_t p = i + (ver == 1 ? 60 : 64), data0 = p + sh + nm;
	if (ns > 100000)
		damaged();
	r.n = ns;
	r.v = zeroed(ns * sizeof *r.v);
	for (uint32_t k = 0; k < ns; k++) {
		Sub *s = &r.v[k];
		uint32_t lo = u32at(d, p), hi = u32at(d, p + 4), next = lo & 1;
		p += 8;
		s->channels = (lo >> 5 & 1) + 1;
		s->offset = ((uint64_t)(lo >> 6) + (uint64_t)(hi & 3) * 0x4000000) * 16;
		s->frames = hi >> 2;
		s->freq = lo >> 1 & 15;
		while (next) {
			uint32_t c = u32at(d, p);
			next = c & 1;
			if ((c >> 25 & 0x7F) == 11) {
				s->has_crc = true;
				s->crc = u32at(d, p + 4);
			}
			p += 4 + (c >> 1 & 0xFFFFFF);
		}
	}
	for (uint32_t k = 0; k < ns; k++) {
		uint64_t end = k + 1 < ns ? r.v[k + 1].offset : dat;
		if (end < r.v[k].offset || data0 + end > d.n)
			damaged();
		r.v[k].start = data0 + r.v[k].offset;
		r.v[k].size = end - r.v[k].offset;
	}
	return r;
}

/* ---------------------------------------------------------------------------- files/sound.txt */

typedef struct { char *name; float min, max, def; uint32_t flags; Guid guid; } InfoParam;
typedef struct { char *path; uint32_t length; int oneshot, is3d, *param, nparam; } InfoEvent;
typedef struct { uint32_t crc, n; uint8_t *p, flag[64]; int nflag; bool used; } Setup;
typedef struct { char *path; uint32_t gain; } Detune;

static InfoParam *ipar;
static Map info_event, global_param;
static Setup *setup;
static Detune *detune;
static int nipar, nsetup, ndetune;

static uint8_t *unhex(const char *s, uint32_t *n)
{
	*n = (uint32_t)strlen(s) / 2;
	uint8_t *b = more(NULL, *n);
	for (uint32_t i = 0; i < *n; i++) {
		unsigned x;
		if (sscanf(s + i * 2, "%2x", &x) != 1)
			bad_info();
		b[i] = (uint8_t)x;
	}
	return b;
}
static Guid hex_guid(const char *s)
{
	uint32_t n;
	uint8_t *b = unhex(s, &n);
	if (n != 16)
		bad_info();
	Guid g;
	memcpy(g.b, b, 16);
	free(b);
	return g;
}
static uint32_t hex_word(const char *s) { return (uint32_t)strtoul(s, NULL, 16); }
static float hex_float(const char *s)
{
	uint32_t u = hex_word(s);
	float f;
	memcpy(&f, &u, 4);
	return f;
}

/* the next word of a line, cut off in place */
static char *word(char **s)
{
	char *w = *s, *e = strchr(w, ' ');
	if (e)
		*e++ = 0;
	*s = e ? e : w + strlen(w);
	return w;
}

/* written by build.py. P: a parameter, G: the number of a global one, E: an event, S: a Vorbis
 * setup header, D: a loudness correction. Floats are the hex of their bits, names come last. */
static void read_info(const char *text)
{
	char *copy = more(NULL, strlen(text) + 1);
	strcpy(copy, text);
	for (char *line = copy, *next; line && *line; line = next) {
		next = strchr(line, '\n');
		if (next)
			*next++ = 0;
		line[strcspn(line, "\r")] = 0;
		char *s = line;
		switch (*word(&s)) {
		case 'P': {
			ipar = more(ipar, (size_t)(nipar + 1) * sizeof *ipar);
			InfoParam *p = &ipar[nipar++];
			p->guid = hex_guid(word(&s));
			p->min = hex_float(word(&s));
			p->max = hex_float(word(&s));
			p->def = hex_float(word(&s));
			p->flags = (uint32_t)strtoul(word(&s), NULL, 10);
			p->name = s;
			break;
		}
		case 'G': {
			int i = atoi(word(&s));
			if (i < 0 || i >= nipar)
				bad_info();
			num_set(&global_param, ipar[i].guid, (uint32_t)i);
			break;
		}
		case 'E': {
			InfoEvent *e = zeroed(sizeof *e);
			Guid g = hex_guid(word(&s));
			e->length = (uint32_t)strtol(word(&s), NULL, 10);
			e->oneshot = atoi(word(&s));
			e->is3d = atoi(word(&s));
			e->nparam = atoi(word(&s));
			if (e->nparam < 0 || e->nparam > 64)
				bad_info();
			e->param = zeroed((size_t)e->nparam * sizeof *e->param);
			for (int i = 0; i < e->nparam; i++) {
				e->param[i] = atoi(word(&s));
				if (e->param[i] < 0 || e->param[i] >= nipar)
					bad_info();
			}
			e->path = s;
			map_set(&info_event, g, e);
			break;
		}
		case 'S': {
			setup = more(setup, (size_t)(nsetup + 1) * sizeof *setup);
			Setup *x = &setup[nsetup++];
			memset(x, 0, sizeof *x);
			x->crc = hex_word(word(&s));
			x->p = unhex(s, &x->n);
			break;
		}
		case 'D':
			detune = more(detune, (size_t)(ndetune + 1) * sizeof *detune);
			detune[ndetune].gain = hex_word(word(&s));
			detune[ndetune++].path = s;
			break;
		default:
			bad_info();
		}
	}
}

/* block flag of each Vorbis mode, read backwards from the end of the setup header */
static uint32_t bits(const Setup *s, long pos, int n)
{
	uint32_t x = 0;
	for (int i = 0; i < n; i++, pos++)
		x |= (uint32_t)(s->p[pos >> 3] >> (pos & 7) & 1) << i;
	return x;
}
static void mode_flags(Setup *s)
{
	long end = (long)s->n * 8 - 1;
	while (end >= 0 && !bits(s, end, 1))
		end--;
	for (int count = 64; count > 0; count--) {
		long start = end - count * 41L - 6;
		if (start < 0 || bits(s, start, 6) + 1 != (uint32_t)count)
			continue;
		int m = 0;
		for (; m < count; m++) {
			long p = start + 6 + m * 41L;
			if (bits(s, p + 1, 16) || bits(s, p + 17, 16))
				break;
			s->flag[m] = (uint8_t)bits(s, p, 1);
		}
		if (m == count) {
			s->nflag = count;
			return;
		}
	}
	bad_info();
}

/* ---------------------------------------------------------------------------- converting */

static Table strs_at = { .width = 2 }, pool = { .width = 1 };
static uint8_t *strs;
static size_t strs_n, strs_cap;

/* where a name is in STRS; each is stored once */
static uint32_t str_off(const void *s, size_t n)
{
	for (int i = 0; i + 1 < strs_at.words; i += 2)
		if (strs_at.v[i + 1] == n && memcmp(strs + strs_at.v[i], s, n) == 0)
			return strs_at.v[i];
	if (strs_n + n + 1 > strs_cap)
		strs = more(strs, strs_cap = (strs_n + n + 1) * 2);
	uint32_t at = (uint32_t)strs_n;
	memcpy(strs + at, s, n);
	strs[at + n] = 0;
	strs_n += n + 1;
	ADD(strs_at, at, (uint32_t)n);
	return at;
}

typedef struct { uint32_t first, n; } Run;   /* a stretch of the pool, or of a table */
static Run pool_run(const Table *l)
{
	Run r = { (uint32_t)pool.words, (uint32_t)l->words };
	for (int i = 0; i < l->words; i++)
		put(&pool, l->v[i]);
	return r;
}

static Map par_idx, tl_ctrl, curve_idx[2], map_idx, auto_idx, bus_idx;
static Table cpts = { .width = 3 }, curves = { .width = 3 }, mpts = { .width = 2 }, maps = { .width = 2 },
             autos = { .width = 3 }, mods = { .width = 14 }, propt = { .width = 6 };
static struct { Guid target; uint32_t prop, row; } *mod;
static int nmod;

static uint32_t curve(Guid g, bool timeline)
{
	uint32_t i = num_get(&curve_idx[timeline], g, NONE);
	if (i != NONE)
		return i;
	const Points *p = map_get(&T.curve, g);
	if (!p)
		damaged();
	uint32_t first = rows(&cpts);
	for (int k = 0; k < p->n; k++)   /* on a timeline, x is a whole number: the bits, not a float */
		ADD(cpts, f2u(timeline ? (float)f2u(p->v[k].x) : p->v[k].x), f2u(p->v[k].y), f2u(p->v[k].sh));
	i = ADD(curves, first, (uint32_t)p->n, timeline);
	num_set(&curve_idx[timeline], g, i);
	return i;
}
static uint32_t mapping(Guid g)
{
	const Points *p = map_get(&T.map, g);
	uint32_t i = num_get(&map_idx, g, NONE);
	if (!p || i != NONE)
		return i;
	uint32_t first = rows(&mpts);
	for (int k = 0; k < p->n; k++)
		ADD(mpts, f2u(p->v[k].x), f2u(p->v[k].y));
	i = ADD(maps, first, (uint32_t)p->n);
	num_set(&map_idx, g, i);
	return i;
}
static uint32_t automation(Guid g)
{
	uint32_t i = num_get(&auto_idx, g, NONE);
	if (i != NONE)
		return i;
	bool tl = map_has(&tl_ctrl, g);
	uint32_t c = curve(*(const Guid *)map_get(&T.ctrl, g), tl), src = NONE;
	const Guid *param = map_get(&T.ctrl_param, g);
	if (!tl && param)
		src = num_get(&par_idx, *param, NONE);
	i = ADD(autos, c, src, 0);
	num_set(&auto_idx, g, i);
	return i;
}
static Run mods_for(Guid owner, uint32_t prop)
{
	Table l = { .width = 1 };
	for (int i = 0; i < nmod; i++)
		if (mod[i].prop == prop && same(mod[i].target, owner))
			put(&l, mod[i].row);
	return pool_run(&l);
}
/* rows of PROP: the automated settings of an object, then those with only a modulator */
static Run prop_list(Props list, Guid owner)
{
	Run out = { rows(&propt), 0 };
	for (int i = 0; i < list.n; i++) {
		Reader r = reader(list.v[i].body);
		uint32_t map = mapping(r_guid(&r));
		Table l = { .width = 1 };
		int ng;
		Guid *g = r_guids(&r, &ng);
		for (int k = 0; k < ng; k++)
			if (map_has(&T.ctrl, g[k]))
				put(&l, automation(g[k]));
		Run a = pool_run(&l), m = mods_for(owner, list.v[i].id);
		ADD(propt, list.v[i].id, map, a.first, a.n, m.first, m.n);
	}
	for (int64_t last = -1;;) {   /* in order of their number */
		int64_t best = -1;
		for (int i = 0; i < nmod; i++) {
			if (mod[i].prop <= last || (best >= 0 && mod[i].prop >= best) || !same(mod[i].target, owner))
				continue;
			int k = 0;
			while (k < list.n && list.v[k].id != mod[i].prop)
				k++;
			if (k == list.n)
				best = mod[i].prop;
		}
		if (best < 0)
			break;
		Run m = mods_for(owner, (uint32_t)best);
		ADD(propt, (uint32_t)best, NONE, 0, 0, m.first, m.n);
		last = best;
	}
	out.n = rows(&propt) - out.first;
	return out.n ? out : (Run){ 0, 0 };
}

static Map allinst, wave_frames;

static uint32_t inst_frames(Guid g, int depth)
{
	const Inst *x = map_get(&allinst, g);
	uint32_t most = 0;
	if (!x || depth > 8)
		return 0;
	if (x->kind == WAVE)
		return num_get(&wave_frames, x->wav, 0);
	for (int i = 0; i < x->nentry; i++) {
		uint32_t f = inst_frames(x->entry[i].g, depth + 1);
		most = f > most ? f : most;
	}
	return most;
}
static bool inst_streams(Guid g, int depth)
{
	const Inst *x = map_get(&allinst, g);
	if (!x || depth > 8)
		return false;
	if (x->kind == WAVE) {
		const Wav *w = map_get(&T.wav, x->wav);
		return w && w->raw.n >= 14 && u32at(w->raw, 10) == 2;
	}
	for (int i = 0; i < x->nentry; i++)
		if (inst_streams(x->entry[i].g, depth + 1))
			return true;
	return false;
}

static const char *const bank_names[3] = { "Master.bank", "sfx.bank", "music.bank" };

static int by_crc(const void *a, const void *b)
{
	uint32_t x = ((const Setup *)a)->crc, y = ((const Setup *)b)->crc;
	return x < y ? -1 : x > y;
}
static int by_place(const void *a, const void *b)
{
	int i = *(const int *)a, k = *(const int *)b;
	const Wav *x = T.wav.val[i], *y = T.wav.val[k];
	int c = strcmp(bank_names[x->bank], bank_names[y->bank]);
	return c ? c : x->subsound != y->subsound ? (x->subsound < y->subsound ? -1 : 1) : i - k;
}
static int by_name(const void *a, const void *b)
{
	int i = *(const int *)a, k = *(const int *)b;
	const Param *x = T.param.val[i], *y = T.param.val[k];
	int c = memcmp(x->name.p, y->name.p, x->name.n < y->name.n ? x->name.n : y->name.n);
	return c ? c : x->name.n != y->name.n ? (x->name.n < y->name.n ? -1 : 1) : i - k;
}
static int *sorted(const Map *m, int (*order)(const void *, const void *))
{
	int *l = zeroed((size_t)m->n * sizeof *l);
	for (int i = 0; i < m->n; i++)
		l[i] = i;
	qsort(l, (size_t)m->n, sizeof *l, order);
	return l;
}

/* the tables of pt.snd, in the order they are in the file */
static Table setp = { .width = 1 }, waves = { .width = 8 }, seeks = { .width = 2 }, params = { .width = 5 },
             pseek = { .width = 1 }, epar = { .width = 1 }, effects = { .width = 5 }, buses = { .width = 7 },
             insts = { .width = 13 }, places = { .width = 3 }, marks = { .width = 4 }, conds = { .width = 4 },
             trans = { .width = 8 }, tls = { .width = 6 }, events = { .width = 17 }, dgan = { .width = 2 },
             tfads = { .width = 4 }, susts = { .width = 5 };
static const uint8_t **blob;   /* the sound data of each wave */
static uint32_t data_len;
static Map wave_idx, fx_idx;

static void make_waves(const Bank bank[3])
{
	Subs fsb[3];
	for (int i = 0; i < 3; i++) {
		fsb[i] = fsb_info(bank[i].d);
		for (uint32_t k = 0; k < fsb[i].n; k++) {
			if (!fsb[i].v[k].has_crc)
				continue;
			int s = 0;
			while (s < nsetup && setup[s].crc != fsb[i].v[k].crc)
				s++;
			if (s == nsetup)
				fail("The game's sound files are not the ones the port was made for. Let Steam verify the game's files, then try again.");
			setup[s].used = true;
		}
	}
	int used = 0;
	for (int i = 0; i < nsetup; i++)
		if (setup[i].used)
			setup[used++] = setup[i];
	nsetup = used;
	qsort(setup, (size_t)nsetup, sizeof *setup, by_crc);
	for (int i = 0; i < nsetup; i++) {
		mode_flags(&setup[i]);
		put(&setp, setup[i].crc);
		put(&setp, setup[i].n);
		for (uint32_t k = 0; k < setup[i].n; k += 4) {
			uint32_t w = 0;
			memcpy(&w, setup[i].p + k, setup[i].n - k < 4 ? setup[i].n - k : 4);
			put(&setp, w);
		}
	}

	int *order = sorted(&T.wav, by_place);
	blob = zeroed((size_t)T.wav.n * sizeof *blob);
	for (int i = 0; i < T.wav.n; i++) {
		const Wav *w = T.wav.val[order[i]];
		if (w->subsound >= fsb[w->bank].n)
			damaged();
		const Sub *s = &fsb[w->bank].v[w->subsound];
		int st = 0;
		while (st < nsetup && (!s->has_crc || setup[st].crc != s->crc))
			st++;
		if (st == nsetup || s->freq != 9)   /* 9: 48 kHz */
			damaged();
		const Setup *su = &setup[st];
		uint32_t mask = 0, seek_first = rows(&seeks), gran = 0, prev = 0, nxt = 0;
		while (mask + 1 < (uint32_t)su->nflag)
			mask = mask * 2 + 1;
		Span d = part(bank[w->bank].d, (size_t)s->start, (size_t)s->size);
		size_t q = 0;
		while (q + 2 <= d.n) {
			uint32_t ln = u16at(d, q);
			if (!ln)
				break;
			uint32_t m = q + 2 < d.n ? d.p[q + 2] >> 1 & mask : 0;
			uint32_t cur = m < (uint32_t)su->nflag && su->flag[m] ? 2048 : 256;
			if (prev)
				gran += (prev >> 2) + (cur >> 2);
			prev = cur;
			if (gran >= nxt) {
				ADD(seeks, gran, (uint32_t)q);
				nxt = gran + SEEK_STEP;
			}
			q += 2 + ln;
		}
		uint32_t len = (uint32_t)(q < d.n ? q : d.n);
		num_set(&wave_frames, T.wav.key[order[i]], s->frames);
		num_set(&wave_idx, T.wav.key[order[i]],
		        ADD(waves, s->channels, (uint32_t)st, s->frames, 0, len, seek_first, rows(&seeks) - seek_first,
		            len <= RESIDENT_MAX));
		blob[i] = d.p;
	}
	for (int res = 1; res >= 0; res--)   /* those kept in memory come first */
		for (uint32_t i = 0; i < rows(&waves); i++) {
			uint32_t *row = waves.v + i * 8;
			if (row[7] != (uint32_t)res)
				continue;
			row[3] = data_len;
			data_len += row[4] + (-row[4] & 15);
		}
}

static void make_params(void)
{
	int *order = sorted(&T.param, by_name);
	for (int i = 0; i < T.param.n; i++) {
		Guid g = T.param.key[order[i]];
		const Param *p = T.param.val[order[i]];
		const uint32_t *gl = map_get(&global_param, g);
		uint32_t name = str_off(p->name.p, p->name.n);
		num_set(&par_idx, g, ADD(params, name, f2u(p->min), f2u(p->max), f2u(gl ? ipar[*gl].def : p->def), gl ? ipar[*gl].flags : 0));
		put(&pseek, p->rest.n >= 8 ? u32at(p->rest, 4) : 0);
	}
	for (int i = 0; i < info_event.n; i++) {
		const InfoEvent *e = info_event.val[i];
		for (int k = 0; k < e->nparam; k++) {
			const InfoParam *p = &ipar[e->param[k]];
			if (map_has(&par_idx, p->guid))
				continue;
			uint32_t name = str_off(p->name, strlen(p->name));
			num_set(&par_idx, p->guid, ADD(params, name, f2u(p->min), f2u(p->max), f2u(p->def), p->flags));
			put(&pseek, 0);
		}
	}
}

static void make_controls(void)
{
	for (int i = 0; i < T.timeline.n; i++) {
		const Timeline *t = T.timeline.val[i];
		for (int k = 0; k < t->ctro.n; k++) {
			Reader r = reader(t->ctro.v[k]);
			int n;
			Guid *g = r_guids(&r, &n);
			for (int j = 0; j < n; j++)
				map_set(&tl_ctrl, g[j], g);
		}
	}
	mod = zeroed((size_t)T.modu.n * sizeof *mod);
	for (int i = 0; i < T.modu.n; i++) {
		const Modu *m = T.modu.val[i];
		uint32_t row[14] = { m->kind, m->prop, f2u(m->amount), f2u(m->a) };
		for (size_t k = 0; k < 10 && k * 4 + 4 <= m->rest.n; k++)
			row[4 + k] = u32at(m->rest, k * 4);
		mod[nmod].target = m->target;
		mod[nmod].prop = m->prop;
		mod[nmod++].row = add_row(&mods, row, 14);
	}
}

static void make_buses(void)
{
	for (int i = 0; i < T.effect.n; i++) {
		const Effect *e = T.effect.val[i];
		uint32_t first = (uint32_t)epar.words;
		for (int k = 0; k < e->n; k++)
			put(&epar, f2u((float)e->v[k]));
		Run p = prop_list(e->props, T.effect.key[i]);
		num_set(&fx_idx, T.effect.key[i], ADD(effects, e->type | (e->flag & 1) << 16, first, (uint32_t)e->n, p.first, p.n));
	}
	/* 3D events whose spatializer ignores their range play 7.8 dB quieter (see sndconv.py) */
	Map far_bus = { 0 };
	for (int i = 0; i < T.event.n; i++) {
		const Event *e = T.event.val[i];
		const Bus *u = map_get(&T.bus, e->mbus);
		const InfoEvent *inf = map_get(&info_event, T.event.key[i]);
		for (int k = 0; u && inf && inf->is3d && k < u->nfx; k++) {
			const Effect *x = map_get(&T.effect, u->fx[k]);
			if (x && x->type == 27 && x->n > 23 && !x->v[23] && !x->blob[23])
				map_set(&far_bus, e->mbus, NULL);
		}
	}
	for (int i = 0; i < T.bus.n; i++)
		num_set(&bus_idx, T.bus.key[i], (uint32_t)i);
	for (int i = 0; i < T.bus.n; i++) {
		const Bus *u = T.bus.val[i];
		Table l = { .width = 1 };
		for (int k = 0; k < u->nfx; k++)
			if (map_has(&fx_idx, u->fx[k]))
				put(&l, num_get(&fx_idx, u->fx[k], 0));
		Run f = pool_run(&l), p = prop_list(u->props, T.bus.key[i]);
		double volume = (double)u->volume + (map_has(&far_bus, T.bus.key[i]) ? -7.8 : 0);
		ADD(buses, (uint32_t)u->kind, u->has_parent ? num_get(&bus_idx, u->parent, NONE) : NONE, f2u((float)volume),
		    f.first, f.n, p.first, p.n);
	}
}

static void make_insts(void)
{
	for (int kind = 0; kind < KINDS; kind++)
		for (int i = 0; i < T.inst[kind].n; i++)
			map_set(&allinst, T.inst[kind].key[i], T.inst[kind].val[i]);
	for (int i = 0; i < allinst.n; i++) {
		const Inst *x = allinst.val[i];
		uint32_t ref = NONE;
		Run l = { 0, 0 };
		if (x->kind == WAVE) {
			ref = num_get(&wave_idx, x->wav, NONE);
		} else if (x->kind == EVENT) {
			for (size_t o = 0; o + 16 <= x->body.n && ref == NONE; o++)
				ref = (uint32_t)map_find(&T.event, guid_at(x->body, o));   /* -1 is NONE */
		} else if (x->kind == MULTI) {
			Table t = { .width = 1 };
			for (int k = 0; k < x->nentry; k++) {
				int e = map_find(&allinst, x->entry[k].g);
				put(&t, e < 0 ? 0 : (uint32_t)e);
				put(&t, x->entry[k].at);
			}
			l = pool_run(&t);
			l.n >>= 1;
		}
		Run p = prop_list(x->props, allinst.key[i]);
		ADD(insts, (uint32_t)x->kind, ref, f2u(x->volume), f2u(x->pitch), x->f114, num_get(&bus_idx, x->bus, NONE),
		    x->mode, l.first, l.n, p.first, p.n, x->f102, x->i24);
	}
}

static void make_transition(uint32_t ti, const Tran *x)
{
	for (size_t o = 0; o + 31 < x->trtl.n; o++) {
		Guid bg = guid_at(x->trtl, o), cg = guid_at(x->trtl, o + 16);
		const Points *p = map_has(&bus_idx, bg) ? map_get(&T.curve, cg) : NULL;
		if (p && p->n >= 2) {
			uint32_t c = curve(cg, true);
			ADD(tfads, ti, num_get(&bus_idx, bg, 0), c, p->v[p->n - 1].y > p->v[0].y);
		}
	}
}

static void make_timelines(void)
{
	Map placed = { 0 };
	for (int i = 0; i < T.timeline.n; i++) {
		const Timeline *t = T.timeline.val[i];
		for (int k = 0; k < t->ninst; k++)
			map_set(&placed, t->inst[k].g, NULL);
	}
	for (int i = 0; i < T.inst[MULTI].n; i++) {
		const Inst *x = T.inst[MULTI].val[i];
		for (int k = 0; k < x->nentry; k++)
			map_set(&placed, x->entry[k].g, NULL);
	}
	/* instruments that an event names itself, not its timeline: they start with it */
	struct Action { Guid timeline, inst; uint32_t frames; } *action = NULL;
	int naction = 0;
	for (int i = 0; i < T.event.n; i++) {
		const Event *e = T.event.val[i];
		for (size_t o = 0; o + 16 <= e->rest.n; o++) {
			Guid g = guid_at(e->rest, o);
			if (!map_has(&allinst, g) || map_has(&placed, g) || !inst_frames(g, 0))
				continue;
			action = more(action, (size_t)(naction + 1) * sizeof *action);
			action[naction++] = (struct Action){ e->timeline, g, inst_frames(g, 0) };
		}
	}
	for (int i = 0; i < T.timeline.n; i++) {
		const Timeline *t = T.timeline.val[i];
		uint32_t pf = rows(&places), mf = rows(&marks), tf = rows(&trans);
		for (int k = 0; k < t->ninst; k++)
			ADD(places, (uint32_t)map_find(&allinst, t->inst[k].g), t->inst[k].at, t->inst[k].len);
		for (int k = 0; k < naction; k++)
			if (same(action[k].timeline, T.timeline.key[i]))
				ADD(places, (uint32_t)map_find(&allinst, action[k].inst), 0, action[k].frames);
		Map pos = { 0 };
		for (int k = 0; k < t->nmark; k++) {
			const Marker *m = &t->mark[k];
			ADD(marks, m->pos, m->len, str_off(m->name.p, m->name.n), 0);
			num_set(&pos, m->g, m->pos);
		}
		for (int k = 0; k < t->ntran; k++) {
			const Tran *x = map_get(&T.tran, t->tran[k]);
			uint32_t cf = rows(&conds);
			for (int c = 0; c < x->ncond; c++)
				ADD(conds, x->cond[c].op, num_get(&par_idx, x->cond[c].param, NONE), f2u(x->cond[c].lo), f2u(x->cond[c].hi));
			make_transition(ADD(trans, num_get(&pos, x->dest, 0), x->a, x->b, cf, rows(&conds) - cf, f2u(x->probability),
			                    x->flags, x->fade), x);
		}
		ADD(tls, pf, rows(&places) - pf, mf, (uint32_t)t->nmark, tf, (uint32_t)t->ntran);
	}
	for (int i = 0; i < T.timeline.n; i++) {
		const Timeline *t = T.timeline.val[i];
		for (int k = 0; k < t->a2.n; k++) {
			Span el = t->a2.v[k];
			if (el.n >= 40 && u32at(el, 8) == 17 && map_has(&par_idx, guid_at(el, 12)))
				ADD(susts, (uint32_t)i, u32at(el, 0), num_get(&par_idx, guid_at(el, 12), 0), u32at(el, 32), u32at(el, 36));
		}
	}
}

static void make_events(void)
{
	static char no_name[1];
	static const InfoEvent unknown = { .path = no_name };
	for (int i = 0; i < T.event.n; i++) {
		const Event *e = T.event.val[i];
		const InfoEvent *inf = map_get(&info_event, T.event.key[i]);
		if (!inf)
			inf = &unknown;
		Table l = { .width = 1 };
		for (int k = 0; k < inf->nparam; k++)
			if (map_has(&par_idx, ipar[inf->param[k]].guid))
				put(&l, num_get(&par_idx, ipar[inf->param[k]].guid, 0));
		Run p = pool_run(&l);
		double spat[5] = { 1, 20, 0, 0, 0 };
		const Bus *u = map_get(&T.bus, e->mbus);
		for (int k = 0; u && k < u->nfx; k++) {
			const Effect *x = map_get(&T.effect, u->fx[k]);
			if (!x || x->type != 27 || x->n < 17)
				continue;
			spat[0] = x->v[12];
			spat[1] = x->v[13];
			spat[2] = x->v[14] == 1 ? x->v[15] : 0;
			spat[3] = x->v[14] == 1 ? x->v[16] : 0;
			spat[4] = x->v[11];
		}
		uint32_t flags = (inf->oneshot ? 1 : 0) | (inf->is3d && spat[1] > spat[0] + 1 && spat[1] != 20 ? 2 : 0);
		int tl = map_find(&T.timeline, e->timeline);
		const Timeline *t = tl < 0 ? NULL : T.timeline.val[tl];
		for (int k = 0; t && k < t->ninst; k++)
			if (inst_streams(t->inst[k].g, 0))
				flags |= 4;
		for (int k = 0; k < ndetune; k++)
			if (strcmp(detune[k].path, inf->path) == 0)
				ADD(dgan, rows(&events), detune[k].gain);
		Span g = { T.event.key[i].b, 16 };
		ADD(events, str_off(inf->path, strlen(inf->path)), tl < 0 ? 0 : (uint32_t)tl, num_get(&bus_idx, e->mbus, NONE),
		    num_get(&bus_idx, e->ibus, NONE), flags, inf->length, p.first, p.n, f2u((float)spat[0]), f2u((float)spat[1]),
		    f2u((float)spat[2]), f2u((float)spat[3]), f2u((float)spat[4]), u32at(g, 0), u32at(g, 4), u32at(g, 8), u32at(g, 12));
	}
}

static void write_out(const char *out)
{
	const struct { const char *id; const Table *t; } sec[] = {
		{ "STRS", NULL }, { "SETP", &setp }, { "WAVE", &waves }, { "SEEK", &seeks }, { "PARM", &params }, { "PSEK", &pseek },
		{ "CPTS", &cpts }, { "CURV", &curves }, { "MPTS", &mpts }, { "MAPS", &maps }, { "AUTO", &autos }, { "MODS", &mods },
		{ "PROP", &propt }, { "EPAR", &epar }, { "EFFX", &effects }, { "BUSS", &buses }, { "INST", &insts },
		{ "PLAC", &places }, { "MARK", &marks }, { "COND", &conds }, { "TRAN", &trans }, { "TIML", &tls },
		{ "EVNT", &events }, { "POOL", &pool }, { "DGAN", &dgan }, { "TFAD", &tfads }, { "SUST", &susts } };
	enum { NSEC = sizeof sec / sizeof *sec };
	size_t at[NSEC], len[NSEC], end = 12 + 12 * (NSEC + 1);
	for (int i = 0; i < NSEC; i++) {
		len[i] = sec[i].t ? (size_t)sec[i].t->words * 4 : strs_n;
		at[i] = (end + 15) & ~(size_t)15;
		end = at[i] + len[i];
	}
	end = (end + 4095) & ~(size_t)4095;

	uint8_t *h = zeroed(end);
	uint32_t w[3] = { 0, SND_VERSION, NSEC + 1 };   /* (every system this runs on is little-endian) */
	memcpy(w, "PTSD", 4);
	memcpy(h, w, 12);
	for (int i = 0; i <= NSEC; i++) {
		memcpy(w, i < NSEC ? sec[i].id : "DATA", 4);
		w[1] = (uint32_t)(i < NSEC ? at[i] : end);
		w[2] = i < NSEC ? (uint32_t)len[i] : data_len;
		memcpy(h + 12 + i * 12, w, 12);
		if (i < NSEC && len[i])
			memcpy(h + at[i], sec[i].t ? (const void *)sec[i].t->v : strs, len[i]);
	}
	FILE *f = fopen(out, "wb");
	bool ok = f && fwrite(h, 1, end, f) == end;
	static const uint8_t zero[16];
	for (int res = 1; res >= 0; res--)
		for (uint32_t i = 0; ok && i < rows(&waves); i++) {
			const uint32_t *row = waves.v + i * 8;
			uint32_t pad = -row[4] & 15;
			if (row[7] == (uint32_t)res)
				ok = fwrite(blob[i], 1, row[4], f) == row[4] && fwrite(zero, 1, pad, f) == pad;
		}
	if (f && fclose(f) != 0)
		ok = false;
	if (!ok)
		fail("A temporary file could not be written. Is the disk full?");
}

bool sound_make(const uint8_t *const bank[3], const size_t size[3], const char *info, const char *out, char *err, size_t errn)
{
	why = err;
	why_n = errn;
	if (setjmp(out_of_here))
		return false;
	Bank b[3];
	for (int i = 0; i < 3; i++) {
		b[i].d = (Span){ bank[i], size[i] };
		b[i].proj = (Nodes){ NULL, 0, 0 };
		Nodes top = walk(b[i].d, 0, size[i]);
		if (!top.n || !top.v[0].list)
			damaged();
		for (int k = 0; k < top.v[0].kids.n; k++)
			if (is(&top.v[0].kids.v[k], "PROJ"))
				b[i].proj = top.v[0].kids.v[k].kids;
	}
	read_info(info);
	for (int i = 0; i < 3; i++)
		parse_bank(&b[i], i);
	make_waves(b);
	make_params();
	make_controls();
	make_buses();
	make_insts();
	make_timelines();
	make_events();
	write_out(out);
	return true;
}
