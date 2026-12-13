/* Collision shapes: an instance's mask (its mask_index or sprite) placed in
 * the room with its scale and rotation. Axis-aligned rectangle masks are
 * decided by the bounding box alone; precise and rotated masks are tested
 * per pixel (pixel centres) inside the overlapping area. */
#include "gm.h"
#include "prof.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

typedef struct Shape {
	double l, t, r, b;           /* world bounding box, half-open */
	const Sprite *s;
	const uint8_t *mask;         /* precise frame mask, or NULL */
	bool simple;                 /* unrotated rectangle: the bbox decides */
	bool rotated;
	double x, y, xs, ys, cs, sn;
} Shape;

static bool use_precise = true;
void col_set_precise(bool on) { use_precise = on; }

static bool shape_of(VM *vm, Instance *in, Shape *sh)
{
	int spr = in->mask_index >= 0 ? in->mask_index : in->sprite_index;
	if (spr < 0 || spr >= vm->data->nsprites)
		return false;
	const Sprite *s = &vm->data->sprites[spr];
	sh->s = s;
	sh->x = in->x;
	sh->y = in->y;
	sh->xs = in->image_xscale;
	sh->ys = in->image_yscale;
	if (sh->xs == 0 || sh->ys == 0)
		return false;
	sh->mask = NULL;
	static int no_precise = -1;
	if (no_precise < 0)
		no_precise = getenv("PT_NO_PRECISE") != NULL;
	if (use_precise && !no_precise && s->sep_masks == 1 && s->nmasks > 0) {
		int f = 0;
		if (s->nmasks > 1) {
			f = (int)floor(in->image_index) % s->nmasks;
			if (f < 0)
				f += s->nmasks;
		}
		sh->mask = s->masks + (size_t)f * s->mask_stride * s->height;
	}
	/* fmod is slow on the Vita and almost every instance has angle 0 */
	double a = in->image_angle == 0 ? 0 : fmod(in->image_angle, 360.0);
	sh->rotated = fabs(a) > 1e-6;
	sh->simple = !sh->mask && !sh->rotated;

	double u0 = (s->bbox_left - s->origin_x) * sh->xs, u1 = (s->bbox_right + 1 - s->origin_x) * sh->xs;
	double v0 = (s->bbox_top - s->origin_y) * sh->ys, v1 = (s->bbox_bottom + 1 - s->origin_y) * sh->ys;
	if (!sh->rotated) {
		sh->cs = 1;
		sh->sn = 0;
		/* GameMaker keeps the bounding box in whole pixels, each edge rounded to the
		 * nearest: room scales stored as float32 (10.000000954) must not reach a pixel
		 * further (the fake floor in ruin_5 relies on it) */
		sh->l = gm_floor(in->x + fmin(u0, u1) + 0.5);
		sh->r = gm_floor(in->x + fmax(u0, u1) + 0.5);
		sh->t = gm_floor(in->y + fmin(v0, v1) + 0.5);
		sh->b = gm_floor(in->y + fmax(v0, v1) + 0.5);
		return true;
	}
	double rad = a * M_PI / 180.0;
	sh->cs = cos(rad);
	sh->sn = sin(rad);
	double us[4] = { u0, u1, u1, u0 }, vs[4] = { v0, v0, v1, v1 };
	sh->l = sh->t = 1e300;
	sh->r = sh->b = -1e300;
	for (int k = 0; k < 4; k++) {
		double wx = in->x + us[k] * sh->cs + vs[k] * sh->sn;
		double wy = in->y - us[k] * sh->sn + vs[k] * sh->cs;
		sh->l = fmin(sh->l, wx);
		sh->r = fmax(sh->r, wx);
		sh->t = fmin(sh->t, wy);
		sh->b = fmax(sh->b, wy);
	}
	return true;
}

/* floor() as an int for |v| < 2^31, without the libm call (exact: same result) */
static inline int ifloor(double v)
{
	int i = (int)v;
	return i - (v < (double)i);
}

/* is the world point inside the shape's mask? */
static bool shape_point(const Shape *sh, double px, double py)
{
	if (px < sh->l || px >= sh->r || py < sh->t || py >= sh->b)
		return false;
	if (sh->simple)
		return true;
	double dx = px - sh->x, dy = py - sh->y;
	if (sh->rotated) {
		double u = dx * sh->cs - dy * sh->sn;
		double v = dx * sh->sn + dy * sh->cs;
		dx = u;
		dy = v;
	}
	const Sprite *s = sh->s;
	/* scale +-1 (nearly every instance) needs no division; the result is exact either way */
	double lu = (sh->xs == 1 ? dx : sh->xs == -1 ? -dx : dx / sh->xs) + s->origin_x;
	double lv = (sh->ys == 1 ? dy : sh->ys == -1 ? -dy : dy / sh->ys) + s->origin_y;
	if (!sh->mask)
		return lu >= s->bbox_left && lu < s->bbox_right + 1 && lv >= s->bbox_top && lv < s->bbox_bottom + 1;
	if (!(lu > -1e9 && lu < 1e9 && lv > -1e9 && lv < 1e9))
		return false;
	int iu = ifloor(lu), iv = ifloor(lv);
	if (iu < 0 || iv < 0 || iu >= s->width || iv >= s->height)
		return false;
	return (sh->mask[(size_t)iv * s->mask_stride + (iu >> 3)] & (0x80 >> (iu & 7))) != 0;
}

/* Pixel range covering [lo, hi); at least one pixel even when lo == hi. */
static void pix_range(double lo, double hi, int *i0, int *i1)
{
	*i0 = (int)floor(lo);
	*i1 = (int)ceil(hi);
	if (*i1 <= *i0)
		*i1 = *i0 + 1;
}

static double clampd(double v, double lo, double hi) { return v < lo ? lo : v > hi ? hi : v; }

/* world offset -> mask offset along one axis; the same arithmetic as shape_point */
static inline double unscale(double d, double sc) { return sc == 1 ? d : sc == -1 ? -d : d / sc; }

bool inst_has_mask(VM *vm, Instance *in)
{
	int spr = in->mask_index >= 0 ? in->mask_index : in->sprite_index;
	return spr >= 0 && spr < vm->data->nsprites;
}

/* The instance's world bounding box, as shape_of computes it, cached on the instance:
 * it depends only on the sprite/mask, position, scale and angle, and most collision
 * candidates (walls) never move, so the candidate loops can reject them by box without
 * building their shapes. False when the instance has no collision shape. */
static bool bbox_cached(VM *vm, Instance *in)
{
	int spr = in->mask_index >= 0 ? in->mask_index : in->sprite_index;
	if (in->cb_valid && in->cb_spr == spr && in->cb_x == in->x && in->cb_y == in->y &&
	    in->cb_xs == in->image_xscale && in->cb_ys == in->image_yscale && in->cb_ang == in->image_angle)
		return in->cb_ok;
	Shape sh;
	in->cb_ok = shape_of(vm, in, &sh);
	if (in->cb_ok) {
		in->cb_l = sh.l;
		in->cb_t = sh.t;
		in->cb_r = sh.r;
		in->cb_b = sh.b;
	}
	in->cb_spr = spr;
	in->cb_x = in->x;
	in->cb_y = in->y;
	in->cb_xs = in->image_xscale;
	in->cb_ys = in->image_yscale;
	in->cb_ang = in->image_angle;
	in->cb_valid = true;
	return in->cb_ok;
}

/* can o overlap the shape me? (the bounding box test of shapes_overlap, from the cache) */
static inline bool bbox_may_hit(VM *vm, const Shape *me, Instance *o)
{
	return bbox_cached(vm, o) && me->l < o->cb_r && o->cb_l < me->r && me->t < o->cb_b && o->cb_t < me->b;
}

void inst_bbox(VM *vm, Instance *in, double *l, double *t, double *r, double *b)
{
	if (!bbox_cached(vm, in)) {
		*l = *r = in->x;
		*t = *b = in->y;
		return;
	}
	*l = in->cb_l;
	*t = in->cb_t;
	*r = in->cb_r;
	*b = in->cb_b;
}

/* ------------------------------------------------------------ collision grid */

/* Large instance lists (walls, blocks) get a uniform grid of 128 px cells, so a query
 * looks only at the instances near it instead of every instance of the object. Exact:
 * the grid yields a superset of the instances whose bounding box can touch the query box,
 * in instance order (creation serial), and the callers run the same tests as before.
 * It stays right because every write to what a bounding box depends on queues the
 * instance (inst_touch) and the queue is applied before each query; creation, destruction
 * (obj_lists_add / remove) update the grids directly, and activation or a room change
 * (g_inst_gen) rebuilds them. PT_GRID_CHECK=1 compares every query with a full scan. */
#define GRID_SHIFT 7
#define GRID_MIN 16           /* smaller lists are scanned */
#define GRID_MAX_CELLS 32     /* instances spanning more cells go on the grid's big list */

/* A cell entry carries a copy of the instance's bounding box, widened to the next float
 * outward, so a query can reject the entries it does not touch without reading the
 * instances themselves (on the Vita those reads were cache misses: ~4000 a frame in
 * ruin_11, most of place_meeting's cost). col_geo_drain refreshes the copies of every
 * moved instance; the exact test (may_touch) still decides for the entries that pass. */
typedef struct { Instance *o; float l, t, r, b; } GEnt;
typedef struct { uint32_t key; bool used; int n, cap; GEnt *v; } GCell;
typedef struct { unsigned gen; bool built; GCell *cells; uint32_t cap, used; Instance **big; int nbig, capbig; } Grid;
static Grid *grids;
static int ngrids;
static VM *grids_vm;
static Instance **geo_q;
static int geo_qn, geo_qcap;
static uint32_t q_stamp;

static void gen_bump_chain(int object);
static bool shape_inputs_changed(Instance *in);

/* the instance a collision query is for: its own queued move stays queued during the query.
 * place_meeting and the like never report the instance asking and work out its shape from
 * its current values, so its cells and its object's cache generation do not matter to its
 * own query. scr_solid / scr_collide move the asking instance, ask, and move it back, pixel
 * by pixel; draining each time recomputed its cells and dropped the cached answers of
 * everything asking about its object (twice per scr_solid call). */
static Instance *geo_skip;

void inst_geo_moved(Instance *in)
{
	if (in->geo_queued)   /* the drain reads the current values: once is enough */
		return;
	in->geo_queued = true;
	if (geo_qn == geo_qcap) {
		geo_qcap = geo_qcap ? geo_qcap * 2 : 256;
		geo_q = realloc(geo_q, geo_qcap * sizeof *geo_q);
	}
	geo_q[geo_qn++] = in;
}

static int cell_of(double v)
{
	if (v < -4194304.0) v = -4194304.0;
	if (v > 4194304.0) v = 4194304.0;
	return ifloor(v / (1 << GRID_SHIFT));
}

static void calc_range(VM *vm, Instance *in)
{
	in->g_known = true;
	in->g_has_range = bbox_cached(vm, in);
	if (!in->g_has_range)
		return;
	in->g_c0 = cell_of(in->cb_l);
	in->g_c1 = cell_of(in->cb_r);
	in->g_r0 = cell_of(in->cb_t);
	in->g_r1 = cell_of(in->cb_b);
	in->g_big = (int64_t)(in->g_c1 - in->g_c0 + 1) * (in->g_r1 - in->g_r0 + 1) > GRID_MAX_CELLS;
}

static uint32_t cell_key(int c, int r) { return ((uint32_t)(c & 0xffff) << 16) | (uint32_t)(r & 0xffff); }

static GCell *cell_get(Grid *G, uint32_t key, bool create)
{
	if (!G->cap) {
		if (!create)
			return NULL;
		G->cap = 256;
		G->cells = calloc(G->cap, sizeof(GCell));
	}
	uint32_t h = (key * 2654435761u) & (G->cap - 1);
	for (;; h = (h + 1) & (G->cap - 1)) {
		GCell *c = &G->cells[h];
		if (!c->used) {
			if (!create)
				return NULL;
			if ((G->used + 1) * 4 >= G->cap * 3) {   /* grow, then retry */
				GCell *old = G->cells;
				uint32_t ocap = G->cap;
				G->cap *= 2;
				G->cells = calloc(G->cap, sizeof(GCell));
				for (uint32_t i = 0; i < ocap; i++)
					if (old[i].used) {
						uint32_t k = (old[i].key * 2654435761u) & (G->cap - 1);
						while (G->cells[k].used)
							k = (k + 1) & (G->cap - 1);
						G->cells[k] = old[i];
					}
				free(old);
				return cell_get(G, key, true);
			}
			c->used = true;
			c->key = key;
			G->used++;
			return c;
		}
		if (c->key == key)
			return c;
	}
}

static void ptr_push(Instance ***v, int *n, int *cap, Instance *in)
{
	if (*n == *cap) {
		*cap = *cap ? *cap * 2 : 4;
		*v = realloc(*v, *cap * sizeof **v);
	}
	(*v)[(*n)++] = in;
}

static void ptr_drop(Instance **v, int *n, Instance *in)
{
	for (int i = 0; i < *n; i++)
		if (v[i] == in) {
			v[i] = v[--*n];   /* order inside a cell does not matter: results are sorted */
			return;
		}
}

/* nearest float at or below / above v */
static inline float f_lo(double v)
{
	float f = (float)v;
	return (double)f > v ? nextafterf(f, -INFINITY) : f;
}
static inline float f_hi(double v)
{
	float f = (float)v;
	return (double)f < v ? nextafterf(f, INFINITY) : f;
}

static void ent_set(GEnt *e, Instance *in)
{
	e->o = in;
	e->l = f_lo(in->cb_l);
	e->t = f_lo(in->cb_t);
	e->r = f_hi(in->cb_r);
	e->b = f_hi(in->cb_b);
}

static void grid_insert(Grid *G, Instance *in)
{
	if (!in->g_has_range)
		return;
	if (in->g_big) {
		ptr_push(&G->big, &G->nbig, &G->capbig, in);
		return;
	}
	for (int c = in->g_c0; c <= in->g_c1; c++)
		for (int r = in->g_r0; r <= in->g_r1; r++) {
			GCell *cl = cell_get(G, cell_key(c, r), true);
			if (cl->n == cl->cap) {
				cl->cap = cl->cap ? cl->cap * 2 : 4;
				cl->v = realloc(cl->v, cl->cap * sizeof *cl->v);
			}
			ent_set(&cl->v[cl->n++], in);
		}
}

/* the instance moved inside the same cells: its entries get the new box */
static void grid_refresh(Grid *G, Instance *in)
{
	if (!in->g_has_range || in->g_big)
		return;
	for (int c = in->g_c0; c <= in->g_c1; c++)
		for (int r = in->g_r0; r <= in->g_r1; r++) {
			GCell *cl = cell_get(G, cell_key(c, r), false);
			if (!cl)
				continue;
			for (int i = 0; i < cl->n; i++)
				if (cl->v[i].o == in) {
					ent_set(&cl->v[i], in);
					break;
				}
		}
}

static void grid_erase(Grid *G, Instance *in)
{
	if (!in->g_has_range)
		return;
	if (in->g_big) {
		ptr_drop(G->big, &G->nbig, in);
		return;
	}
	for (int c = in->g_c0; c <= in->g_c1; c++)
		for (int r = in->g_r0; r <= in->g_r1; r++) {
			GCell *cl = cell_get(G, cell_key(c, r), false);
			if (!cl)
				continue;
			for (int i = 0; i < cl->n; i++)
				if (cl->v[i].o == in) {
					cl->v[i] = cl->v[--cl->n];   /* order inside a cell does not matter: results are sorted */
					break;
				}
		}
}

static void grid_free(Grid *G)
{
	for (uint32_t i = 0; i < G->cap; i++)
		free(G->cells[i].v);
	free(G->cells);
	free(G->big);
	memset(G, 0, sizeof *G);
}

static Grid *grid_current(VM *vm, int slot)
{
	if (grids_vm != vm || slot < 0 || slot >= ngrids)
		return NULL;
	Grid *G = &grids[slot];
	return (G->built && G->gen == g_inst_gen) ? G : NULL;
}

void col_grid_add(VM *vm, int slot, Instance *in)
{
	Grid *G = grid_current(vm, slot);
	if (!G)
		return;
	if (!in->g_known || in->geo_queued)
		col_geo_drain(vm), calc_range(vm, in);
	grid_insert(G, in);
}

void col_grid_remove(VM *vm, int slot, Instance *in)
{
	Grid *G = grid_current(vm, slot);
	if (G && in->g_known)
		grid_erase(G, in);
}

/* applies the queued moves: each moved instance changes cells in every current grid that
 * holds it (those of its object, its ancestors and "all") */
static bool shape_inputs_changed(Instance *in)
{
	int spr = in->mask_index >= 0 ? in->mask_index : in->sprite_index;
	if (in->cm_known && in->cm_spr == spr && in->cm_x == in->x && in->cm_y == in->y && in->cm_xs == in->image_xscale &&
	    in->cm_ys == in->image_yscale && in->cm_ang == in->image_angle)
		return false;
	in->cm_known = true;
	in->cm_spr = spr;
	in->cm_x = in->x;
	in->cm_y = in->y;
	in->cm_xs = in->image_xscale;
	in->cm_ys = in->image_yscale;
	in->cm_ang = in->image_angle;
	return true;
}

void col_geo_drain(VM *vm)
{
	if (geo_qn == 0 || (geo_qn == 1 && geo_q[0] == geo_skip))   /* only the asking instance: stays queued */
		return;
	PROF_SZONE_BEGIN(PZ_COL_DRAIN);
	int keep = 0;
	for (int qi = 0; qi < geo_qn; qi++) {
		Instance *in = geo_q[qi];
		if (in == geo_skip && !in->destroyed) {
			geo_q[keep++] = in;
			continue;
		}
		in->geo_queued = false;
		if (in->destroyed)
			continue;
		/* the collision cache's answers about this object hold unless the shape really
		 * changed (many instances rewrite x or sprite_index every frame with the same value) */
		if (shape_inputs_changed(in))
			gen_bump_chain(in->object_index);
		if (!in->g_known) {
			calc_range(vm, in);
			continue;
		}
		bool oh = in->g_has_range, ob = in->g_big;
		int32_t c0 = in->g_c0, c1 = in->g_c1, r0 = in->g_r0, r1 = in->g_r1;
		calc_range(vm, in);
		if (grids_vm != vm || !in->active)
			continue;
		if (oh == in->g_has_range && (!oh || (ob == in->g_big && c0 == in->g_c0 && c1 == in->g_c1 &&
		                                      r0 == in->g_r0 && r1 == in->g_r1))) {
			if (!oh || ob)
				continue;
			int guard = 0;
			for (int o = in->object_index;; o = vm->data->objects[o].parent) {
				Grid *G = grid_current(vm, o >= 0 ? o : vm->data->nobjects);
				if (G)
					grid_refresh(G, in);
				if (o < 0 || guard++ > 64)
					break;
			}
			continue;
		}
		bool nh = in->g_has_range, nb = in->g_big;
		int32_t n0 = in->g_c0, n1 = in->g_c1, m0 = in->g_r0, m1 = in->g_r1;
		int guard = 0;
		for (int o = in->object_index;; o = vm->data->objects[o].parent) {
			Grid *G = grid_current(vm, o >= 0 ? o : vm->data->nobjects);
			if (G) {
				in->g_has_range = oh, in->g_big = ob, in->g_c0 = c0, in->g_c1 = c1, in->g_r0 = r0, in->g_r1 = r1;
				grid_erase(G, in);
				in->g_has_range = nh, in->g_big = nb, in->g_c0 = n0, in->g_c1 = n1, in->g_r0 = m0, in->g_r1 = m1;
				grid_insert(G, in);
			}
			if (o < 0 || guard++ > 64)
				break;
		}
	}
	geo_qn = keep;
	PROF_SZONE_END(PZ_COL_DRAIN);
}

static Grid *grid_for(VM *vm, int slot, GMObject *const *list, int n)
{
	if (grids_vm != vm) {
		for (int i = 0; i < ngrids; i++)
			grid_free(&grids[i]);
		free(grids);
		ngrids = vm->data->nobjects + 1;
		grids = calloc(ngrids, sizeof(Grid));
		grids_vm = vm;
	}
	Grid *G = &grids[slot];
	if (G->built && G->gen == g_inst_gen)
		return G;
	grid_free(G);
	for (int i = 0; i < n; i++) {
		if (list[i]->type != OBJ_INSTANCE)
			continue;
		Instance *in = (Instance *)list[i];
		if (!in->g_known)
			calc_range(vm, in);
		grid_insert(G, in);
	}
	G->gen = g_inst_gen;
	G->built = true;
	return G;
}

static inline bool may_touch(VM *vm, Instance *o, double l, double t, double r, double b)
{
	return bbox_cached(vm, o) && o->cb_l <= r && l <= o->cb_r && o->cb_t <= b && t <= o->cb_b;
}

static int scan_candidates(VM *vm, GMObject *const *list, int n, double l, double t, double r, double b,
                           Instance ***buf, int *cap)
{
	int k = 0;
	for (int i = 0; i < n; i++) {
		if (list[i]->type != OBJ_INSTANCE)
			continue;
		Instance *o = (Instance *)list[i];
		if (!o->destroyed && may_touch(vm, o, l, t, r, b))
			ptr_push(buf, &k, cap, o);
	}
	return k;
}

bool col_grid_off(void)
{
	static int off = -1;
	if (off < 0)
		off = getenv("PT_NO_GRID") != NULL;
	return off;
}

int col_candidates(VM *vm, RValue target, double l, double t, double r, double b, Instance ***buf, int *cap)
{
	if (col_grid_off()) {   /* debug: every instance of the target, as before the grid */
		GMObject *const *list;
		int n = inst_view(vm, target, &list), k = 0;
		for (int i = 0; i < n; i++)
			if (list[i]->type == OBJ_INSTANCE)
				ptr_push(buf, &k, cap, (Instance *)list[i]);
		return k;
	}
	/* one pixel of slack each way: the callers' own tests decide */
	l -= 1, t -= 1, r += 1, b += 1;
	GMObject *const *list;
	int n = inst_view(vm, target, &list);
	bool numeric = rv_is_number(target) && target.kind != VT_OBJECT;
	int64_t id = numeric ? rv_to_int(target) : -1000;
	if (n < GRID_MIN || !(id == -3 || (id >= 0 && id < vm->data->nobjects)))
		return scan_candidates(vm, list, n, l, t, r, b, buf, cap);
	int c0 = cell_of(l), c1 = cell_of(r), r0 = cell_of(t), r1 = cell_of(b);
	if ((int64_t)(c1 - c0 + 1) * (r1 - r0 + 1) > 64)
		return scan_candidates(vm, list, n, l, t, r, b, buf, cap);
	col_geo_drain(vm);
	Grid *G = grid_for(vm, id == -3 ? vm->data->nobjects : (int)id, list, n);
	uint32_t st = ++q_stamp;
	int k = 0;
	for (int c = c0; c <= c1; c++)
		for (int rr = r0; rr <= r1; rr++) {
			GCell *cl = cell_get(G, cell_key(c, rr), false);
			if (!cl)
				continue;
			const GEnt *e = cl->v;
			for (int i = 0; i < cl->n; i++) {
				if (!(e[i].l <= r && l <= e[i].r && e[i].t <= b && t <= e[i].b))
					continue;   /* the box copy holds the instance's box: no touch possible */
				Instance *o = e[i].o;
				if (o->g_stamp == st)
					continue;
				o->g_stamp = st;
				if (!o->destroyed && may_touch(vm, o, l, t, r, b))
					ptr_push(buf, &k, cap, o);
			}
		}
	for (int i = 0; i < G->nbig; i++) {
		Instance *o = G->big[i];
		if (o->g_stamp != st && !o->destroyed && may_touch(vm, o, l, t, r, b)) {
			o->g_stamp = st;
			ptr_push(buf, &k, cap, o);
		}
	}
	/* instance order (insertion sort: a handful of hits) */
	Instance **v = *buf;
	for (int i = 1; i < k; i++) {
		Instance *x = v[i];
		int j = i - 1;
		while (j >= 0 && v[j]->serial > x->serial) {
			v[j + 1] = v[j];
			j--;
		}
		v[j + 1] = x;
	}
	static int check = -1;
	if (check < 0)
		check = getenv("PT_GRID_CHECK") != NULL;
	if (check) {
		static Instance **sb;
		static int scap;
		static unsigned long bad, total;
		int m = scan_candidates(vm, list, n, l, t, r, b, &sb, &scap);
		total++;
		if (m != k || memcmp(sb, v, k * sizeof *v) != 0) {
			if (bad++ < 20)
				fprintf(stderr, "[grid] MISMATCH slot %lld: grid %d, scan %d candidates (box %.1f,%.1f..%.1f,%.1f)\n",
				        (long long)id, k, m, l, t, r, b);
		}
		if ((total & 0xffff) == 0 || bad == 1)
			fprintf(stderr, "[grid] check: %lu queries, %lu mismatches\n", total, bad);
	}
	return k;
}

static bool shapes_overlap(const Shape *a, const Shape *b)
{
	if (!(a->l < b->r && b->l < a->r && a->t < b->b && b->t < a->b))
		return false;
	if (g_prof_on)
		g_prof_col_bbox++;
	if (a->simple && b->simple)
		return true;
	double L = fmax(a->l, b->l), R = fmin(a->r, b->r), T = fmax(a->t, b->t), B = fmin(a->b, b->b);
	int i0, i1, j0, j1;
	pix_range(L, R, &i0, &i1);
	pix_range(T, B, &j0, &j1);
	/* hoisted out of the pixel loop: nextafter is a slow libm call on the Vita */
	const double Rm = nextafter(R, L), Bm = nextafter(B, T);
	/* every tested point lies inside both bounding boxes, where a simple shape is solid,
	 * so only the precise / rotated shapes need the per-pixel test */
	const Shape *p = a->simple ? b : a, *q = a->simple || b->simple ? NULL : b;
	if (g_prof_on)
		g_prof_col_pix += (uint64_t)(j1 - j0) * (i1 - i0);
	if (!q && p->mask && !p->rotated) {
		/* the common case (a precise mask against a rectangle), row by row: the same
		 * tests as shape_point, with the row lookup done once per row. Every point is
		 * inside p's bounding box (L..Rm, T..Bm), so that check is skipped. */
		const Sprite *s = p->s;
		if (fabs(p->xs) >= 1 && fabs(p->ys) >= 1) {
			/* Scale >= 1 (nearly always): along a row the sample points are at most
			 * 1 px apart (clamping at the edges only brings them closer), so in the mask
			 * they are at most 1/|scale| <= 1 column apart and the columns they land on
			 * are exactly the contiguous run between the first and last sample; rows
			 * likewise. Test that rectangle of mask bits a byte at a time. */
			double ua = unscale(clampd(i0 + 0.5, L, Rm) - p->x, p->xs) + s->origin_x;
			double ub = unscale(clampd(i1 - 0.5, L, Rm) - p->x, p->xs) + s->origin_x;
			double va = unscale(clampd(j0 + 0.5, T, Bm) - p->y, p->ys) + s->origin_y;
			double vb = unscale(clampd(j1 - 0.5, T, Bm) - p->y, p->ys) + s->origin_y;
			if (ua > -1e9 && ua < 1e9 && ub > -1e9 && ub < 1e9 && va > -1e9 && va < 1e9 && vb > -1e9 && vb < 1e9) {
				int u0 = ifloor(fmin(ua, ub)), u1 = ifloor(fmax(ua, ub));
				int v0 = ifloor(fmin(va, vb)), v1 = ifloor(fmax(va, vb));
				if (u0 < 0) u0 = 0;
				if (v0 < 0) v0 = 0;
				if (u1 >= s->width) u1 = s->width - 1;
				if (v1 >= s->height) v1 = s->height - 1;
				if (u0 > u1 || v0 > v1)
					return false;
				int b0 = u0 >> 3, b1 = u1 >> 3;
				uint8_t m0 = (uint8_t)(0xff >> (u0 & 7)), m1 = (uint8_t)(0xff << (7 - (u1 & 7)));
				for (int v = v0; v <= v1; v++) {
					const uint8_t *row = p->mask + (size_t)v * s->mask_stride;
					if (b0 == b1) {
						if (row[b0] & m0 & m1)
							return true;
						continue;
					}
					if ((row[b0] & m0) || (row[b1] & m1))
						return true;
					for (int k = b0 + 1; k < b1; k++)
						if (row[k])
							return true;
				}
				return false;
			}
		}
		for (int j = j0; j < j1; j++) {
			double dy = clampd(j + 0.5, T, Bm) - p->y;
			double lv = unscale(dy, p->ys) + s->origin_y;
			if (!(lv > -1e9 && lv < 1e9))
				continue;
			int iv = ifloor(lv);
			if (iv < 0 || iv >= s->height)
				continue;
			const uint8_t *row = p->mask + (size_t)iv * s->mask_stride;
			for (int i = i0; i < i1; i++) {
				double dx = clampd(i + 0.5, L, Rm) - p->x;
				double lu = unscale(dx, p->xs) + s->origin_x;
				if (!(lu > -1e9 && lu < 1e9))
					continue;
				int iu = ifloor(lu);
				if (iu >= 0 && iu < s->width && (row[iu >> 3] & (0x80 >> (iu & 7))))
					return true;
			}
		}
		return false;
	}
	/* A rotated shape against a rectangle: in each row only the pixels near the span
	 * where the row crosses the shape can be inside, so solve the shape's local bounds
	 * for x, widen the span by a few pixels (far more than any rounding error) and run
	 * the exact point test on that span only. */
	double ulo = 0, uhi = 0, vlo = 0, vhi = 0, Au = 0, Av = 0;
	const bool span = !q && p->rotated;
	if (span) {
		const Sprite *s = p->s;
		if (p->mask) {
			ulo = 0, uhi = s->width, vlo = 0, vhi = s->height;
		} else {
			ulo = s->bbox_left, uhi = s->bbox_right + 1, vlo = s->bbox_top, vhi = s->bbox_bottom + 1;
		}
		ulo -= s->origin_x, uhi -= s->origin_x, vlo -= s->origin_y, vhi -= s->origin_y;
		Au = p->cs / p->xs, Av = p->sn / p->ys;  /* d(local u)/d(px), d(local v)/d(px) */
	}
	for (int j = j0; j < j1; j++) {
		double py = clampd(j + 0.5, T, Bm);
		int ia = i0, ib = i1;
		if (span) {
			/* local u = Au * (px - x) + Bu, local v = Av * (px - x) + Bv (origin excluded) */
			double dy = py - p->y, Bu = -dy * p->sn / p->xs, Bv = dy * p->cs / p->ys;
			double xa = -1e300, xb = 1e300;
			if (fabs(Au) > 1e-9) {
				double e0 = (ulo - Bu) / Au, e1 = (uhi - Bu) / Au;
				xa = fmax(xa, fmin(e0, e1)), xb = fmin(xb, fmax(e0, e1));
			}
			if (fabs(Av) > 1e-9) {
				double e0 = (vlo - Bv) / Av, e1 = (vhi - Bv) / Av;
				xa = fmax(xa, fmin(e0, e1)), xb = fmin(xb, fmax(e0, e1));
			}
			xa += p->x - 4, xb += p->x + 4;
			if (xa > i0)
				ia = xa < i1 ? (int)xa : i1;
			if (xb < i1)
				ib = xb > i0 ? (int)xb + 1 : i0;
		}
		for (int i = ia; i < ib; i++) {
			double px = clampd(i + 0.5, L, Rm);
			if (shape_point(p, px, py) && (!q || shape_point(q, px, py)))
				return true;
		}
	}
	return false;
}

bool inst_overlap(VM *vm, Instance *a, Instance *b)
{
	Shape sa, sb;
	return shape_of(vm, a, &sa) && shape_of(vm, b, &sb) && shapes_overlap(&sa, &sb);
}

bool inst_point(VM *vm, Instance *in, double px, double py)
{
	Shape sh;
	if (!bbox_cached(vm, in) || px < in->cb_l || px >= in->cb_r || py < in->cb_t || py >= in->cb_b)
		return false;
	return shape_of(vm, in, &sh) && shape_point(&sh, px, py);
}

/* rectangle given inclusive, as GameMaker's collision_rectangle does */
bool inst_rect(VM *vm, Instance *in, double l, double t, double r, double b)
{
	Shape sh;
	if (l > r) { double k = l; l = r; r = k; }
	if (t > b) { double k = t; t = b; b = k; }
	if (!bbox_cached(vm, in) || !(l < in->cb_r && in->cb_l <= r && t < in->cb_b && in->cb_t <= b))
		return false;
	if (!shape_of(vm, in, &sh))
		return false;
	if (sh.simple)
		return true;
	double L = fmax(l, sh.l), R = fmin(r + 1, sh.r), T = fmax(t, sh.t), B = fmin(b + 1, sh.b);
	int i0, i1, j0, j1;
	pix_range(L, R, &i0, &i1);
	pix_range(T, B, &j0, &j1);
	const double Rm = nextafter(R, L), Bm = nextafter(B, T);
	for (int j = j0; j < j1; j++)
		for (int i = i0; i < i1; i++)
			if (shape_point(&sh, clampd(i + 0.5, L, Rm), clampd(j + 0.5, T, Bm)))
				return true;
	return false;
}

static bool seg_hits_rect(double x1, double y1, double x2, double y2, double l, double t, double r, double b)
{
	/* Liang-Barsky clip */
	double dx = x2 - x1, dy = y2 - y1, u0 = 0, u1 = 1;
	double p[4] = { -dx, dx, -dy, dy }, q[4] = { x1 - l, r - x1, y1 - t, b - y1 };
	for (int i = 0; i < 4; i++) {
		if (p[i] == 0) {
			if (q[i] < 0) return false;
		} else {
			double u = q[i] / p[i];
			if (p[i] < 0) { if (u > u1) return false; if (u > u0) u0 = u; }
			else { if (u < u0) return false; if (u < u1) u1 = u; }
		}
	}
	return true;
}

bool inst_line(VM *vm, Instance *in, double x1, double y1, double x2, double y2)
{
	Shape sh;
	if (!bbox_cached(vm, in) || !seg_hits_rect(x1, y1, x2, y2, in->cb_l, in->cb_t, in->cb_r, in->cb_b))
		return false;
	if (!shape_of(vm, in, &sh))
		return false;
	if (sh.simple)
		return true;
	double len = hypot(x2 - x1, y2 - y1);
	int steps = (int)ceil(len * 2) + 1;
	for (int k = 0; k <= steps; k++) {
		double f = (double)k / steps;
		if (shape_point(&sh, x1 + (x2 - x1) * f, y1 + (y2 - y1) * f))
			return true;
	}
	return false;
}

/* ellipse inscribed in the inclusive rectangle l,t,r,b */
bool inst_ellipse(VM *vm, Instance *in, double l, double t, double r, double b)
{
	Shape sh;
	if (!shape_of(vm, in, &sh))
		return false;
	if (l > r) { double k = l; l = r; r = k; }
	if (t > b) { double k = t; t = b; b = k; }
	double cx = (l + r) / 2, cy = (t + b) / 2, rx = fmax((r - l) / 2, 0.5), ry = fmax((b - t) / 2, 0.5);
	if (sh.simple) {
		double nx = clampd(cx, sh.l, sh.r) - cx, ny = clampd(cy, sh.t, sh.b) - cy;
		return (nx * nx) / (rx * rx) + (ny * ny) / (ry * ry) <= 1.0;
	}
	double L = fmax(l, sh.l), R = fmin(r + 1, sh.r), T = fmax(t, sh.t), B = fmin(b + 1, sh.b);
	if (L >= R || T >= B)
		return false;
	int i0, i1, j0, j1;
	pix_range(L, R, &i0, &i1);
	pix_range(T, B, &j0, &j1);
	for (int j = j0; j < j1; j++)
		for (int i = i0; i < i1; i++) {
			double px = i + 0.5, py = j + 0.5, nx = (px - cx) / rx, ny = (py - cy) / ry;
			if (nx * nx + ny * ny <= 1.0 && shape_point(&sh, px, py))
				return true;
		}
	return false;
}

/* First instance matching target that overlaps self placed at (x, y). */
/* ---- collision result cache
 * Most collision queries in a busy room come from instances that do not move asking about
 * objects that do not move either: every obj_cutoffsmall asks each frame whether its wall is
 * still there, collectibles and pizza boxes ask about the player and walls (ruin_11: ~400 of
 * ~500 place_meeting calls a frame). collide_at keeps its answers in a table. An answer is
 * reused for the same instance asking again with the same position, target object, sprite or
 * mask, scale and angle, while nothing of the target object (or its children) has been moved,
 * reshaped, created or destroyed since (obj_gen, bumped by inst_geo_moved, which every write
 * to a bounding-box input goes through, and by the object lists' add and remove), and no
 * instance was activated or deactivated and the room did not change (g_inst_gen). Answers
 * that depend on an animation frame (a precise mask with several frames, on either side) are
 * not kept. PT_NO_COLMEMO=1 turns it off; PT_COLMEMO_CHECK=1 recomputes every reused answer
 * and reports differences. */
#define CM_SIZE 4096   /* two-way: a key may sit in either slot of its pair */
typedef struct {
	Instance *self;
	int32_t sid;
	int target, spr;
	double x, y, xs, ys, ang;
	uint32_t gen, igen, used;
	Instance *hit;
} CMEnt;
static CMEnt *cmemo;
static uint32_t *obj_gen;
static int obj_gen_n;
static VM *gen_vm;
unsigned long long g_colmemo_hits, g_colmemo_misses;

void col_gen_bump(int slot)
{
	if (obj_gen && slot >= 0 && slot < obj_gen_n)
		obj_gen[slot]++;
}

static void gen_bump_chain(int object)
{
	if (!obj_gen || object < 0 || object >= obj_gen_n - 1)
		return;
	int guard = 0;
	for (int o = object;; o = gen_vm->data->objects[o].parent) {
		obj_gen[o >= 0 ? o : obj_gen_n - 1]++;
		if (o < 0 || guard++ > 64)
			break;
	}
}

/* does the answer depend on an animation frame? (a precise mask with several frames) */
static bool frame_dependent(VM *vm, Instance *in)
{
	int spr = in->mask_index >= 0 ? in->mask_index : in->sprite_index;
	if (spr < 0 || spr >= vm->data->nsprites)
		return false;
	const Sprite *s = &vm->data->sprites[spr];
	return s->sep_masks == 1 && s->nmasks > 1;
}

static Instance *collide_at_now(VM *vm, Instance *self, double x, double y, RValue target, bool *frame_dep);

static Instance *collide_at_inner(VM *vm, Instance *self, double x, double y, RValue target);

/* the profiler's key for a collision target */
static int col_key(VM *vm, RValue target)
{
	if (!rv_is_number(target) || target.kind == VT_OBJECT)
		return -4;
	int64_t t = rv_to_int(target);
	return t >= 0 && t < vm->data->nobjects ? (int)t : t == -3 ? -3 : t >= 100000 ? -2 : -4;
}

Instance *collide_at(VM *vm, Instance *self, double x, double y, RValue target)
{
	PROF_SZONE_BEGIN(PZ_COL);
	uint64_t ct = g_prof_col ? prof_col_begin() : 0;
	geo_skip = self;
	Instance *r = collide_at_inner(vm, self, x, y, target);
	geo_skip = NULL;
	if (g_prof_col)
		prof_col_end(ct, col_key(vm, target));
	PROF_SZONE_END(PZ_COL);
	return r;
}

static Instance *collide_at_inner(VM *vm, Instance *self, double x, double y, RValue target)
{
	if (!self)
		return NULL;
	static int mode = -1;   /* 0 off, 1 on, 2 on + check */
	if (mode < 0)
		mode = getenv("PT_NO_COLMEMO") ? 0 : getenv("PT_COLMEMO_CHECK") ? 2 : 1;
	int tobj = -1;
	if (mode && rv_is_number(target) && target.kind != VT_OBJECT) {
		int64_t t = rv_to_int(target);
		if (t >= 0 && t < vm->data->nobjects)
			tobj = (int)t;
	}
	if (tobj < 0 || frame_dependent(vm, self)) {
		bool fd;
		return collide_at_now(vm, self, x, y, target, &fd);
	}
	if (gen_vm != vm) {
		free(obj_gen);
		free(cmemo);
		obj_gen_n = vm->data->nobjects + 1;
		obj_gen = calloc(obj_gen_n, sizeof *obj_gen);
		cmemo = calloc(CM_SIZE, sizeof *cmemo);
		gen_vm = vm;
	}
	int spr = self->mask_index >= 0 ? self->mask_index : self->sprite_index;
	uint64_t xb, yb;
	memcpy(&xb, &x, 8);
	memcpy(&yb, &y, 8);
	uint64_t h = (uint64_t)(uint32_t)self->id * 0x9E3779B97F4A7C15ull ^ (uint64_t)tobj * 0xC2B2AE3D27D4EB4Full ^
	             xb * 0x165667B19E3779F9ull ^ (yb + 0x27D4EB2F165667C5ull) * 0x85EBCA77C2B2AE63ull;
	CMEnt *pair = &cmemo[(h ^ h >> 29) & (CM_SIZE - 2)];
	if (geo_qn)
		col_geo_drain(vm);   /* queued writes: bump the generations of what really changed */
	CMEnt *e = NULL;
	for (int k = 0; k < 2 && !e; k++) {
		CMEnt *c = &pair[k];
		if (c->self == self && c->sid == self->id && c->target == tobj && c->x == x && c->y == y && c->spr == spr &&
		    c->xs == self->image_xscale && c->ys == self->image_yscale && c->ang == self->image_angle)
			e = c;
	}
	if (e && e->gen == obj_gen[tobj] && e->igen == g_inst_gen) {
		e->used = (uint32_t)vm->frame;
		g_colmemo_hits++;
		if (mode == 2) {
			bool fd;
			Instance *now = collide_at_now(vm, self, x, y, target, &fd);
			if (now != e->hit)
				fprintf(stderr, "[colmemo] MISMATCH: instance %d (%s) at %g,%g vs object %s: cached %d, now %d\n",
				        self->id, vm->data->objects[self->object_index].name, x, y, vm->data->objects[tobj].name,
				        e->hit ? e->hit->id : -1, now ? now->id : -1);
		}
		return e->hit;
	}
	g_colmemo_misses++;
	{
		static int logf = -2;
		if (logf == -2)
			logf = getenv("PT_COLMEMO_LOG") ? atoi(getenv("PT_COLMEMO_LOG")) : -1;
		if (logf >= 0 && (int)vm->frame == logf)
			fprintf(stderr, "[colmemo] miss %s -> %s%s\n", vm->data->objects[self->object_index].name,
			        vm->data->objects[tobj].name, e ? " (stale)" : "");
	}
	col_geo_drain(vm);   /* nothing queued: the next write to any target bumps its generation */
	bool fd = false;
	Instance *hit = collide_at_now(vm, self, x, y, target, &fd);
	if (!e)   /* the same key's old slot, else the pair's less recently used one */
		e = pair[0].used <= pair[1].used ? &pair[0] : &pair[1];
	if (!fd) {
		*e = (CMEnt){ self, self->id, tobj, spr, x, y, self->image_xscale, self->image_yscale, self->image_angle,
		              obj_gen[tobj], g_inst_gen, (uint32_t)vm->frame, hit };
	} else if (e->self == self) {
		e->self = NULL;
	}
	return hit;
}

static Instance *collide_at_now(VM *vm, Instance *self, double x, double y, RValue target, bool *frame_dep)
{
	double ox = self->x, oy = self->y;
	self->x = x;
	self->y = y;
	Shape me;
	bool ok = shape_of(vm, self, &me);
	self->x = ox;
	self->y = oy;
	if (!ok)
		return NULL;

	static Instance **cand;
	static int ccap;
	PROF_SZONE_BEGIN(PZ_COL_CAND);
	int n = col_candidates(vm, target, me.l, me.t, me.r, me.b, &cand, &ccap);
	PROF_SZONE_END(PZ_COL_CAND);
	if (g_prof_on) {
		g_prof_col_calls++;
		g_prof_col_cand += n;
	}
	PROF_SZONE_BEGIN(PZ_COL_TEST);
	Instance *hit = NULL;
	for (int i = 0; i < n; i++) {
		Instance *o = cand[i];
		Shape sh;
		if (o == self || o->destroyed || !bbox_may_hit(vm, &me, o) || !shape_of(vm, o, &sh))
			continue;
		if (sh.mask && sh.s->nmasks > 1)
			*frame_dep = true;
		if (shapes_overlap(&me, &sh)) {
			hit = o;
			break;
		}
	}
	PROF_SZONE_END(PZ_COL_TEST);
	return hit;
}

/* All instances matching target that overlap self placed at (x, y). */
static int collide_all_at_inner(VM *vm, Instance *self, double x, double y, RValue target, Instance ***out);

int collide_all_at(VM *vm, Instance *self, double x, double y, RValue target, Instance ***out)
{
	PROF_SZONE_BEGIN(PZ_COL);
	uint64_t ct = g_prof_col ? prof_col_begin() : 0;
	geo_skip = self;
	int r = collide_all_at_inner(vm, self, x, y, target, out);
	geo_skip = NULL;
	if (g_prof_col)
		prof_col_end(ct, col_key(vm, target));
	PROF_SZONE_END(PZ_COL);
	return r;
}

static int collide_all_at_inner(VM *vm, Instance *self, double x, double y, RValue target, Instance ***out)
{
	*out = NULL;
	if (!self)
		return 0;
	double ox = self->x, oy = self->y;
	self->x = x;
	self->y = y;
	Shape me;
	bool ok = shape_of(vm, self, &me);
	self->x = ox;
	self->y = oy;
	if (!ok)
		return 0;
	static Instance **cand;
	static int ccap;
	PROF_SZONE_BEGIN(PZ_COL_CAND);
	int n = col_candidates(vm, target, me.l, me.t, me.r, me.b, &cand, &ccap);
	PROF_SZONE_END(PZ_COL_CAND);
	if (g_prof_on) {
		g_prof_col_calls++;
		g_prof_col_cand += n;
	}
	/* the result lives until the next call (callers use it at once): no malloc per call */
	static Instance **hits;
	static int hcap;
	if (n > hcap) {
		hcap = n * 2;
		hits = realloc(hits, (size_t)hcap * sizeof(Instance *));
	}
	int nh = 0;
	PROF_SZONE_BEGIN(PZ_COL_TEST);
	for (int i = 0; i < n; i++) {
		Instance *o = cand[i];
		Shape sh;
		if (o != self && !o->destroyed && bbox_may_hit(vm, &me, o) && shape_of(vm, o, &sh) &&
		    shapes_overlap(&me, &sh))
			hits[nh++] = o;
	}
	PROF_SZONE_END(PZ_COL_TEST);
	*out = hits;
	return nh;
}
