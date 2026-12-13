/* Game-level built-ins: instances, collisions, events, rooms, layers,
 * cameras, sprites. Drawing, audio, input and platform calls are headless
 * stand-ins for now and return plausible values. */
#include "audio.h"
#include "builtins.h"

static Instance *self_inst(VM *vm)
{
	return (vm->self && vm->self->type == OBJ_INSTANCE) ? (Instance *)vm->self : NULL;
}

static RValue inst_value(Instance *in)
{
	return in ? rv_real(in->id) : rv_real(-4);   /* noone */
}

/* ----------------------------------------------------------- instances */

BI(instance_create_depth)
{
	UNUSED;
	GMObject *oo = vm->other;
	vm->other = vm->self;
	Instance *in = inst_create(vm, R(0), R(1), (int)I(3), 0, false);
	if (in) {
		in->depth = R(2);
		GMObject *os = vm->self;
		event_perform(vm, in, in->object_index, EV_PRECREATE, 0);
		event_perform(vm, in, in->object_index, EV_CREATE, 0);
		in->created = true;
		vm->self = os;
	}
	vm->other = oo;
	*ret = inst_value(in);
}

BI(instance_create_layer)
{
	UNUSED;
	RtLayer *L = NULL;
	if (argc > 2 && args[2].kind == VT_STRING)
		L = layer_find_name(vm, S(2));
	else
		L = layer_find(vm, (int32_t)I(2));
	Instance *in = inst_create(vm, R(0), R(1), (int)I(3), 0, false);
	if (in) {
		if (L) {
			in->layer = L->id;
			in->depth = L->depth;
		}
		GMObject *oo = vm->other;
		vm->other = vm->self;
		event_perform(vm, in, in->object_index, EV_PRECREATE, 0);
		event_perform(vm, in, in->object_index, EV_CREATE, 0);
		in->created = true;
		vm->other = oo;
	}
	*ret = inst_value(in);
}

BI(instance_destroy)
{
	UNUSED;
	bool run = argc < 2 || B(1);
	if (argc == 0) {
		inst_destroy(vm, self_inst(vm), true);
	} else {
		GMObject **list;
		int n = inst_collect(vm, args[0], &list);
		for (int i = 0; i < n; i++)
			if (list[i]->type == OBJ_INSTANCE)
				inst_destroy(vm, (Instance *)list[i], run);
		free(list);
	}
	*ret = rv_undef();
}

BI(instance_exists)
{
	UNUSED;
	GMObject *const *list;
	int n = inst_view(vm, argc ? args[0] : rv_undef(), &list);
	bool found = false;
	for (int i = 0; i < n && !found; i++)
		found = list[i]->type != OBJ_INSTANCE || !((Instance *)list[i])->destroyed;
	*ret = rv_bool(found);
}

BI(instance_number)
{
	UNUSED;
	GMObject *const *list;
	int n = inst_view(vm, args[0], &list);
	*ret = rv_real(n);
}

BI(instance_find)
{
	UNUSED;
	GMObject *const *list;
	int n = inst_view(vm, args[0], &list);
	int64_t k = I(1);
	*ret = (k >= 0 && k < n && list[k]->type == OBJ_INSTANCE) ? inst_value((Instance *)list[k]) : rv_real(-4);
}

static void nearest(VM *vm, RValue *ret, int argc, RValue *args, bool far)
{
	GMObject *const *list;
	int n = inst_view(vm, args[2], &list);
	Instance *best = NULL;
	double bd = far ? -1 : 1e300, x = R(0), y = R(1);
	for (int i = 0; i < n; i++) {
		Instance *in = (Instance *)list[i];
		if (in->hdr.type != OBJ_INSTANCE)
			continue;
		double d = hypot(in->x - x, in->y - y);
		if (far ? d > bd : d < bd) { bd = d; best = in; }
	}
	*ret = inst_value(best);
}
BI(instance_nearest) { UNUSED; nearest(vm, ret, argc, args, false); }
BI(instance_furthest) { UNUSED; nearest(vm, ret, argc, args, true); }

static void set_active(VM *vm, RValue target, bool active, bool notme)
{
	/* a few changes update the lists in place (inst_lists_activated); many rebuild them */
	static Instance **tog;
	static int ntog, captog, full = -1;
	if (full < 0)
		full = getenv("PT_ACT_REBUILD") != NULL;
	ntog = 0;
	unsigned gen0 = g_inst_gen;
	/* the same instances without walking all of them (obj_cullingsystem calls this ~10 times
	 * a frame): an instance id is one lookup; switching an object off takes its active list */
	GMObject *const *view = NULL;
	int nview = -1;
	if (target.kind != VT_UNDEFINED && rv_is_number(target) && target.kind != VT_OBJECT && !notme && !full) {
		int64_t id = rv_to_int(target);
		static GMObject *one;
		if (id >= 100000) {
			one = (GMObject *)inst_find(vm, (int32_t)id);
			view = &one;
			nview = one ? 1 : 0;
		} else if (!active && (id == -3 || (id >= 0 && id < vm->data->nobjects))) {
			nview = inst_view(vm, target, &view);
		}
	}
	for (Instance *in = nview >= 0 ? NULL : vm->instances; nview < 0 && in; in = in->next_all) {
		if (in->destroyed)
			continue;
		if (notme && (GMObject *)in == vm->self)
			continue;
		bool match;
		if (target.kind == VT_UNDEFINED) {
			match = true;
		} else {
			int64_t id = rv_to_int(target);
			match = id >= 100000 ? in->id == id : (id == -3 || obj_is_child(vm, in->object_index, (int)id));
		}
		if (match && in->active != active) {
			in->active = active;
			if (ntog == captog) {
				captog = captog ? captog * 2 : 64;
				tog = realloc(tog, captog * sizeof *tog);
			}
			tog[ntog++] = in;
		}
	}
	for (int i = 0; i < nview; i++) {   /* the list stays as it is until the updates below */
		Instance *in = (Instance *)view[i];
		if (in->destroyed || in->active == active)
			continue;
		in->active = active;
		if (ntog == captog) {
			captog = captog ? captog * 2 : 64;
			tog = realloc(tog, captog * sizeof *tog);
		}
		tog[ntog++] = in;
	}
	if (ntog == 0)
		return;
	if (full || ntog > 48 || g_inst_gen != gen0) {
		g_inst_gen++;
		return;
	}
	for (int i = 0; i < ntog; i++)
		(active ? inst_lists_activated : inst_lists_deactivated)(vm, tog[i]);
}
BI(instance_activate_all) { UNUSED; set_active(vm, rv_undef(), true, false); *ret = rv_undef(); }
BI(instance_deactivate_all) { UNUSED; set_active(vm, rv_undef(), false, B(0)); *ret = rv_undef(); }
BI(instance_activate_object) { UNUSED; set_active(vm, args[0], true, false); *ret = rv_undef(); }
BI(instance_deactivate_object) { UNUSED; set_active(vm, args[0], false, false); *ret = rv_undef(); }

/* ----------------------------------------------------------- collisions */

BI(place_meeting)
{
	UNUSED;
	*ret = rv_bool(collide_at(vm, self_inst(vm), R(0), R(1), args[2]) != NULL);
}

BI(instance_place)
{
	UNUSED;
	*ret = inst_value(collide_at(vm, self_inst(vm), R(0), R(1), args[2]));
}

static int list_add_hits(VM *vm, int list_id, Instance **hits, int n);

BI(instance_place_list)
{
	UNUSED;
	Instance **hits;
	int nh = collide_all_at(vm, self_inst(vm), R(0), R(1), args[2], &hits);
	*ret = rv_real(list_add_hits(vm, (int)I(3), hits, nh));   /* hits: collide_all_at's own buffer */
}

/* shape tests shared by position_meeting, instance_position and collision_* */
enum { SH_POINT, SH_RECT, SH_LINE, SH_ELLIPSE };

static bool shape_hits(VM *vm, Instance *o, int kind, const double *c, bool prec)
{
	col_set_precise(prec);
	bool h;
	switch (kind) {
	case SH_POINT: h = inst_point(vm, o, c[0], c[1]); break;
	case SH_RECT: h = inst_rect(vm, o, c[0], c[1], c[2], c[3]); break;
	case SH_LINE: h = inst_line(vm, o, c[0], c[1], c[2], c[3]); break;
	default: h = inst_ellipse(vm, o, c[0], c[1], c[2], c[3]); break;
	}
	col_set_precise(true);
	return h;
}

/* Instances matching target hit by the shape. Fills all (if given), returns the first. */
static Instance *collision_shape(VM *vm, RValue target, bool notme, int kind, const double *c, bool prec,
                                 Instance ***all, int *nall)
{
	/* the shape's box: a point, or the corners of the rectangle / line / ellipse box */
	double l = c[0], t = c[1], r = c[0], b = c[1];
	if (kind != SH_POINT) {
		l = fmin(c[0], c[2]), r = fmax(c[0], c[2]);
		t = fmin(c[1], c[3]), b = fmax(c[1], c[3]);
	}
	static Instance **cand;
	static int ccap;
	int n = col_candidates(vm, target, l - 1, t - 1, r + 1, b + 1, &cand, &ccap);
	Instance *hit = NULL;
	if (all) {
		*all = malloc((n ? n : 1) * sizeof(Instance *));
		*nall = 0;
	}
	for (int i = 0; i < n; i++) {
		Instance *o = cand[i];
		if (o->destroyed || (notme && (GMObject *)o == vm->self))
			continue;
		if (shape_hits(vm, o, kind, c, prec)) {
			if (!hit) hit = o;
			if (all) (*all)[(*nall)++] = o;
			else break;
		}
	}
	return hit;
}

/* sorts hits by distance from (x, y) for the ordered list variants */
static double sort_x, sort_y;
static int cmp_dist(const void *a, const void *b)
{
	const Instance *p = *(Instance *const *)a, *q = *(Instance *const *)b;
	double dp = hypot(p->x - sort_x, p->y - sort_y), dq = hypot(q->x - sort_x, q->y - sort_y);
	return dp < dq ? -1 : dp > dq;
}

static void shape_list(VM *vm, RValue *ret, RValue target, bool notme, int kind, const double *c, bool prec,
                       int list_id, bool ordered, double ox, double oy)
{
	Instance **hits;
	int n = 0;
	collision_shape(vm, target, notme, kind, c, prec, &hits, &n);
	if (ordered && n > 1) {
		sort_x = ox;
		sort_y = oy;
		qsort(hits, n, sizeof *hits, cmp_dist);
	}
	*ret = rv_real(list_add_hits(vm, list_id, hits, n));
	free(hits);
}

bool inst_has_point(VM *vm, Instance *in, double x, double y)
{
	double c[2] = { x, y };
	return collision_shape(vm, rv_real(in->id), false, SH_POINT, c, true, NULL, NULL) != NULL;
}

BI(position_meeting)
{
	UNUSED;
	double c[2] = { R(0), R(1) };
	*ret = rv_bool(collision_shape(vm, args[2], false, SH_POINT, c, true, NULL, NULL) != NULL);
}
BI(instance_position)
{
	UNUSED;
	double c[2] = { R(0), R(1) };
	*ret = inst_value(collision_shape(vm, args[2], false, SH_POINT, c, true, NULL, NULL));
}
BI(instance_position_list)
{
	UNUSED;
	double c[2] = { R(0), R(1) };
	shape_list(vm, ret, args[2], false, SH_POINT, c, true, (int)I(3), B(4), c[0], c[1]);
}
BI(collision_point)
{
	UNUSED;
	double c[2] = { R(0), R(1) };
	*ret = inst_value(collision_shape(vm, args[2], B(4), SH_POINT, c, B(3), NULL, NULL));
}
BI(collision_point_list)
{
	UNUSED;
	double c[2] = { R(0), R(1) };
	shape_list(vm, ret, args[2], B(4), SH_POINT, c, B(3), (int)I(5), B(6), c[0], c[1]);
}
BI(collision_line)
{
	UNUSED;
	double c[4] = { R(0), R(1), R(2), R(3) };
	*ret = inst_value(collision_shape(vm, args[4], B(6), SH_LINE, c, B(5), NULL, NULL));
}
BI(collision_line_list)
{
	UNUSED;
	double c[4] = { R(0), R(1), R(2), R(3) };
	shape_list(vm, ret, args[4], B(6), SH_LINE, c, B(5), (int)I(7), B(8), c[0], c[1]);
}
BI(collision_rectangle)
{
	UNUSED;
	double c[4] = { R(0), R(1), R(2), R(3) };
	*ret = inst_value(collision_shape(vm, args[4], B(6), SH_RECT, c, B(5), NULL, NULL));
}
BI(collision_rectangle_list)
{
	UNUSED;
	double c[4] = { R(0), R(1), R(2), R(3) };
	shape_list(vm, ret, args[4], B(6), SH_RECT, c, B(5), (int)I(7), B(8), (c[0] + c[2]) / 2, (c[1] + c[3]) / 2);
}
BI(collision_circle)
{
	UNUSED;
	double r = R(2), c[4] = { R(0) - r, R(1) - r, R(0) + r, R(1) + r };
	*ret = inst_value(collision_shape(vm, args[3], B(5), SH_ELLIPSE, c, B(4), NULL, NULL));
}
BI(collision_circle_list)
{
	UNUSED;
	double r = R(2), c[4] = { R(0) - r, R(1) - r, R(0) + r, R(1) + r };
	shape_list(vm, ret, args[3], B(5), SH_ELLIPSE, c, B(4), (int)I(6), B(7), R(0), R(1));
}
BI(collision_ellipse)
{
	UNUSED;
	double c[4] = { R(0), R(1), R(2), R(3) };
	*ret = inst_value(collision_shape(vm, args[4], B(6), SH_ELLIPSE, c, B(5), NULL, NULL));
}
BI(collision_ellipse_list)
{
	UNUSED;
	double c[4] = { R(0), R(1), R(2), R(3) };
	shape_list(vm, ret, args[4], B(6), SH_ELLIPSE, c, B(5), (int)I(7), B(8), (c[0] + c[2]) / 2, (c[1] + c[3]) / 2);
}

/* adds instance ids to a ds_list through the builtin so ids stay real */
static int list_add_hits(VM *vm, int list_id, Instance **hits, int n)
{
	static int idx = -2;   /* a name search over every built-in: once, not per call */
	if (idx == -2)
		idx = builtin_lookup("ds_list_add");
	for (int i = 0; i < n; i++) {
		RValue a[2] = { rv_real(list_id), rv_real(hits[i]->id) };
		RValue r = rv_undef();
		builtin_call(vm, idx, &r, 2, a);
		rv_release(r);
	}
	return n;
}

BI(distance_to_point)
{
	UNUSED;
	Instance *s = self_inst(vm);
	if (!s) { *ret = rv_real(0); return; }
	double l, t, r, b;
	inst_bbox(vm, s, &l, &t, &r, &b);
	double x = R(0), y = R(1);
	double dx = x < l ? l - x : x > r ? x - r : 0;
	double dy = y < t ? t - y : y > b ? y - b : 0;
	*ret = rv_real(hypot(dx, dy));
}

BI(distance_to_object)
{
	UNUSED;
	Instance *s = self_inst(vm);
	*ret = rv_real(1e6);
	if (!s)
		return;
	double l, t, r, b;
	inst_bbox(vm, s, &l, &t, &r, &b);
	GMObject *const *list;
	int n = inst_view(vm, args[0], &list);
	double best = 1e6;
	for (int i = 0; i < n; i++) {
		Instance *o = (Instance *)list[i];
		if (o == s || o->hdr.type != OBJ_INSTANCE)
			continue;
		double l2, t2, r2, b2;
		inst_bbox(vm, o, &l2, &t2, &r2, &b2);
		double dx = fmax(0, fmax(l2 - r, l - r2)), dy = fmax(0, fmax(t2 - b, t - b2));
		best = fmin(best, hypot(dx, dy));
	}
	*ret = rv_real(best);
}

BI(move_towards_point)
{
	UNUSED;
	Instance *s = self_inst(vm);
	if (s) {
		double dir = atan2(-(R(1) - s->y), R(0) - s->x);
		s->speed = R(2);
		s->direction = fmod(dir * 180 / M_PI + 360, 360);
		s->hspeed = s->speed * cos(dir);
		s->vspeed = -s->speed * sin(dir);
	}
	*ret = rv_undef();
}

BI(move_snap)
{
	UNUSED;
	Instance *s = self_inst(vm);
	if (s) {
		double h = R(0), v = R(1);
		if (h > 0) s->x = round(s->x / h) * h;
		if (v > 0) s->y = round(s->y / v) * v;
		inst_touch(s);
	}
	*ret = rv_undef();
}

/* --------------------------------------------------------------- events */

BI(event_inherited) { UNUSED; event_inherited_call(vm); *ret = rv_undef(); }

BI(event_perform)
{
	UNUSED;
	Instance *s = self_inst(vm);
	if (s)
		event_perform(vm, s, s->object_index, (int)I(0), (int)I(1));
	*ret = rv_undef();
}

BI(event_user)
{
	UNUSED;
	Instance *s = self_inst(vm);
	if (s)
		event_perform(vm, s, s->object_index, EV_OTHER, 10 + (int)I(0));
	*ret = rv_undef();
}

/* ---------------------------------------------------------------- assets */

BI(object_get_name)
{
	UNUSED;
	int64_t o = I(0);
	*ret = rv_str(o >= 0 && o < vm->data->nobjects ? vm->data->objects[o].name : "<undefined>");
}
BI(object_get_parent)
{
	UNUSED;
	int64_t o = I(0);
	*ret = rv_real(o >= 0 && o < vm->data->nobjects ? vm->data->objects[o].parent : -1);
}

/* asset_get_index: name -> index, objects first, then sprites, rooms, scripts; the first
 * entry of a list with that name wins. The game calls it every frame (The Noise's sprites
 * are looked up by name), so each list gets a hash table of name -> first index, rebuilt
 * when the list's length changes (sprite_add appends; names never change once set). */
typedef struct {
	int *slot;        /* index + 1, 0 = empty */
	int cap, built;   /* built = list length the table was made for, -1 = never */
} NameIndex;

static uint32_t name_hash(const char *s)
{
	uint32_t h = 2166136261u;
	for (; *s; s++)
		h = (h ^ (uint8_t)*s) * 16777619u;
	return h;
}

static void ni_build(NameIndex *t, int n, const char *(*name_of)(GameData *, int), GameData *gd)
{
	int cap = 64;
	while (cap < n * 2)
		cap <<= 1;
	free(t->slot);
	t->slot = calloc((size_t)cap, sizeof *t->slot);
	t->cap = cap;
	t->built = n;
	for (int i = 0; i < n; i++) {
		const char *nm = name_of(gd, i);
		if (!nm)
			continue;
		uint32_t h = name_hash(nm) & (uint32_t)(cap - 1);
		for (;; h = (h + 1) & (uint32_t)(cap - 1)) {
			int e = t->slot[h];
			if (!e) { t->slot[h] = i + 1; break; }
			if (strcmp(name_of(gd, e - 1), nm) == 0)
				break;   /* an earlier entry has this name */
		}
	}
}

static int ni_find(NameIndex *t, int n, const char *(*name_of)(GameData *, int), GameData *gd, const char *key)
{
	if (t->built != n)
		ni_build(t, n, name_of, gd);
	uint32_t h = name_hash(key) & (uint32_t)(t->cap - 1);
	for (;; h = (h + 1) & (uint32_t)(t->cap - 1)) {
		int e = t->slot[h];
		if (!e)
			return -1;
		if (strcmp(name_of(gd, e - 1), key) == 0)
			return e - 1;
	}
}

static const char *nm_object(GameData *gd, int i) { return gd->objects[i].name; }
static const char *nm_sprite(GameData *gd, int i) { return gd->sprites[i].name; }
static const char *nm_room(GameData *gd, int i) { return gd->rooms[i].name; }
static const char *nm_script(GameData *gd, int i) { return gd->script_names[i]; }

BI(asset_get_index)
{
	UNUSED;
	static NameIndex t_obj = { NULL, 0, -1 }, t_spr = { NULL, 0, -1 }, t_room = { NULL, 0, -1 }, t_scr = { NULL, 0, -1 };
	const char *n = S(0);
	GameData *gd = vm->data;
	int i;
	if ((i = ni_find(&t_obj, gd->nobjects, nm_object, gd, n)) >= 0) { *ret = rv_real(i); return; }
	if ((i = ni_find(&t_spr, gd->nsprites, nm_sprite, gd, n)) >= 0) { *ret = rv_real(i); return; }
	if ((i = ni_find(&t_room, gd->nrooms, nm_room, gd, n)) >= 0) { *ret = rv_real(i); return; }
	char sn[256];
	snprintf(sn, sizeof(sn), "gml_Script_%s", n);
	int a = ni_find(&t_scr, gd->nscripts, nm_script, gd, sn);
	int b = ni_find(&t_scr, gd->nscripts, nm_script, gd, n);
	i = a < 0 ? b : b < 0 ? a : a < b ? a : b;   /* the first script matching either name */
	*ret = rv_real(i);
}

/* --------------------------------------------------------------- sprites */

static Sprite *spr(VM *vm, RValue v)
{
	int64_t i = rv_to_int(v);
	return (i >= 0 && i < vm->data->nsprites) ? &vm->data->sprites[i] : NULL;
}
BI(sprite_exists) { UNUSED; *ret = rv_bool(spr(vm, args[0]) != NULL); }
BI(sprite_get_number) { UNUSED; Sprite *s = spr(vm, args[0]); *ret = rv_real(s ? s->nframes : 0); }
BI(sprite_get_width) { UNUSED; Sprite *s = spr(vm, args[0]); *ret = rv_real(s ? s->width : 0); }
BI(sprite_get_height) { UNUSED; Sprite *s = spr(vm, args[0]); *ret = rv_real(s ? s->height : 0); }
BI(sprite_get_xoffset) { UNUSED; Sprite *s = spr(vm, args[0]); *ret = rv_real(s ? s->origin_x : 0); }
BI(sprite_get_yoffset) { UNUSED; Sprite *s = spr(vm, args[0]); *ret = rv_real(s ? s->origin_y : 0); }
BI(sprite_get_name) { UNUSED; Sprite *s = spr(vm, args[0]); *ret = rv_str(s ? s->name : "<undefined>"); }
BI(sprite_get_speed) { UNUSED; Sprite *s = spr(vm, args[0]); *ret = rv_real(s ? s->speed : 1); }
BI(sprite_get_bbox_top) { UNUSED; Sprite *s = spr(vm, args[0]); *ret = rv_real(s ? s->bbox_top : 0); }
BI(sprite_get_bbox_bottom) { UNUSED; Sprite *s = spr(vm, args[0]); *ret = rv_real(s ? s->bbox_bottom : 0); }

/* ---------------------------------------------------------------- rooms */

BI(room_goto) { UNUSED; room_goto(vm, (int)I(0)); *ret = rv_undef(); }
BI(room_get_name)
{
	UNUSED;
	int64_t r = I(0);
	*ret = rv_str(r >= 0 && r < vm->data->nrooms ? vm->data->rooms[r].name : "<undefined>");
}
BI(game_end) { UNUSED; vm->game_end = true; *ret = rv_undef(); }
BI(game_restart) { UNUSED; vm->game_restart = true; *ret = rv_undef(); }
BI(game_set_speed) { UNUSED; if (I(1) == 0 /* gamespeed_fps */) vm->room_speed = (int)I(0); *ret = rv_undef(); }

/* --------------------------------------------------------------- layers */

static RtLayer *layer_arg(VM *vm, RValue v)
{
	if (v.kind == VT_STRING)
		return layer_find_name(vm, v.s->text);
	return layer_find(vm, (int32_t)rv_to_int(v));
}

BI(layer_get_id) { UNUSED; RtLayer *L = layer_find_name(vm, S(0)); *ret = rv_real(L ? L->id : -1); }
BI(layer_exists) { UNUSED; *ret = rv_bool(layer_arg(vm, args[0]) != NULL); }
BI(layer_get_name) { UNUSED; RtLayer *L = layer_arg(vm, args[0]); *ret = rv_str(L ? L->name : ""); }
BI(layer_get_depth) { UNUSED; RtLayer *L = layer_arg(vm, args[0]); *ret = rv_real(L ? L->depth : 0); }
BI(layer_depth)
{
	UNUSED;
	RtLayer *L = layer_arg(vm, args[0]);
	if (L) {
		L->depth = R(1);
		for (Instance *in = vm->instances; in; in = in->next_all)
			if (in->layer == L->id)
				in->depth = L->depth;
	}
	*ret = rv_undef();
}
BI(layer_get_visible) { UNUSED; RtLayer *L = layer_arg(vm, args[0]); *ret = rv_bool(L && L->visible); }
BI(layer_set_visible) { UNUSED; RtLayer *L = layer_arg(vm, args[0]); if (L) L->visible = B(1); *ret = rv_undef(); }
BI(layer_get_x) { UNUSED; RtLayer *L = layer_arg(vm, args[0]); *ret = rv_real(L ? L->x : 0); }
BI(layer_get_y) { UNUSED; RtLayer *L = layer_arg(vm, args[0]); *ret = rv_real(L ? L->y : 0); }
BI(layer_x) { UNUSED; RtLayer *L = layer_arg(vm, args[0]); if (L) L->x = R(1); *ret = rv_undef(); }
BI(layer_y) { UNUSED; RtLayer *L = layer_arg(vm, args[0]); if (L) L->y = R(1); *ret = rv_undef(); }
BI(layer_get_hspeed) { UNUSED; RtLayer *L = layer_arg(vm, args[0]); *ret = rv_real(L ? L->hspeed : 0); }
BI(layer_get_vspeed) { UNUSED; RtLayer *L = layer_arg(vm, args[0]); *ret = rv_real(L ? L->vspeed : 0); }
BI(layer_hspeed) { UNUSED; RtLayer *L = layer_arg(vm, args[0]); if (L) L->hspeed = R(1); *ret = rv_undef(); }
BI(layer_vspeed) { UNUSED; RtLayer *L = layer_arg(vm, args[0]); if (L) L->vspeed = R(1); *ret = rv_undef(); }
BI(layer_create)
{
	UNUSED;
	RtLayer *L = layer_new(vm, R(0), argc > 1 ? S(1) : "");
	L->type = 2;
	*ret = rv_real(L->id);
}
BI(layer_destroy) { UNUSED; RtLayer *L = layer_arg(vm, args[0]); if (L) L->deleted = true; *ret = rv_undef(); }
BI(layer_get_all)
{
	UNUSED;
	GMArray *a = arr_new(0);
	for (int i = 0; i < vm->nlayers; i++)
		if (!vm->layers[i].deleted)
			arr_set(a, a->len, rv_real(vm->layers[i].id));
	*ret = rv_array(a);
}
/* The scripts a layer runs before and after it is drawn (draw.c): the palette of the Noise's
 * ring (The Noise's or The Doise's), the red pulse of the WAR backgrounds. Anything that is
 * not a script takes them off again (warbg_stop passes noone). */
static int script_code_of(VM *vm, RValue f)
{
	GameData *gd = vm->data;
	if (f.kind == VT_OBJECT && f.o && f.o->type == OBJ_METHOD)
		return ((Method *)f.o)->is_builtin ? -1 : ((Method *)f.o)->func;
	if (!rv_is_number(f))
		return -1;
	int64_t i = rv_to_int(f);
	if (i >= FUNCREF_BUILTIN_BASE)
		return i - FUNCREF_BUILTIN_BASE < gd->nfuncs ? gd->funcs[i - FUNCREF_BUILTIN_BASE].code : -1;
	return i >= 0 && i < gd->nscripts ? gd->script_code[i] : -1;
}
BI(layer_script_begin) { UNUSED; RtLayer *L = layer_arg(vm, args[0]); if (L) L->script_begin = script_code_of(vm, args[1]); *ret = rv_undef(); }
BI(layer_script_end) { UNUSED; RtLayer *L = layer_arg(vm, args[0]); if (L) L->script_end = script_code_of(vm, args[1]); *ret = rv_undef(); }
BI(layer_force_draw_depth) { UNUSED; *ret = rv_undef(); }

/* background elements: the element id is the layer id */
BI(layer_background_get_id) { UNUSED; RtLayer *L = layer_arg(vm, args[0]); *ret = rv_real(L && L->type == 1 ? L->id : -1); }
BI(layer_background_exists) { UNUSED; RtLayer *L = layer_arg(vm, args[0]); *ret = rv_bool(L && L->type == 1); }
BI(layer_background_create)
{
	UNUSED;
	RtLayer *L = layer_arg(vm, args[0]);
	if (L) { L->type = 1; L->bg_sprite = (int)I(1); L->bg_visible = true; }
	*ret = rv_real(L ? L->id : -1);
}
static RtLayer *bg(VM *vm, RValue v) { RtLayer *L = layer_find(vm, (int32_t)rv_to_int(v)); return L; }
BI(layer_background_get_sprite) { UNUSED; RtLayer *L = bg(vm, args[0]); *ret = rv_real(L ? L->bg_sprite : -1); }
BI(layer_background_sprite) { UNUSED; RtLayer *L = bg(vm, args[0]); if (L) L->bg_sprite = (int)I(1); *ret = rv_undef(); }
BI(layer_background_change) { UNUSED; RtLayer *L = bg(vm, args[0]); if (L) L->bg_sprite = (int)I(1); *ret = rv_undef(); }
BI(layer_background_visible) { UNUSED; RtLayer *L = bg(vm, args[0]); if (L) L->bg_visible = B(1); *ret = rv_undef(); }
BI(layer_background_alpha) { UNUSED; RtLayer *L = bg(vm, args[0]); if (L) L->bg_alpha = R(1); *ret = rv_undef(); }
BI(layer_background_blend) { UNUSED; RtLayer *L = bg(vm, args[0]); if (L) L->bg_blend = (uint32_t)I(1); *ret = rv_undef(); }
BI(layer_background_speed) { UNUSED; RtLayer *L = bg(vm, args[0]); if (L) L->bg_speed = R(1); *ret = rv_undef(); }
BI(layer_background_index) { UNUSED; RtLayer *L = bg(vm, args[0]); if (L) L->bg_index = R(1); *ret = rv_undef(); }
BI(layer_background_htiled) { UNUSED; RtLayer *L = bg(vm, args[0]); if (L) L->bg_htiled = B(1); *ret = rv_undef(); }
BI(layer_background_vtiled) { UNUSED; RtLayer *L = bg(vm, args[0]); if (L) L->bg_vtiled = B(1); *ret = rv_undef(); }
BI(layer_background_stretch) { UNUSED; RtLayer *L = bg(vm, args[0]); if (L) L->bg_stretch = B(1); *ret = rv_undef(); }
BI(layer_background_xscale) { UNUSED; *ret = rv_undef(); }
BI(layer_background_yscale) { UNUSED; *ret = rv_undef(); }
BI(layer_background_get_index) { UNUSED; RtLayer *L = bg(vm, args[0]); *ret = rv_real(L ? L->bg_index : 0); }
BI(layer_background_get_htiled) { UNUSED; RtLayer *L = bg(vm, args[0]); *ret = rv_bool(L && L->bg_htiled); }
BI(layer_background_get_vtiled) { UNUSED; RtLayer *L = bg(vm, args[0]); *ret = rv_bool(L && L->bg_vtiled); }
BI(layer_background_get_stretch) { UNUSED; RtLayer *L = bg(vm, args[0]); *ret = rv_bool(L && L->bg_stretch); }
BI(layer_background_get_xscale) { UNUSED; *ret = rv_real(1); }
BI(layer_background_get_yscale) { UNUSED; *ret = rv_real(1); }
BI(layer_background_get_blend) { UNUSED; RtLayer *L = bg(vm, args[0]); *ret = rv_real(L ? L->bg_blend : 0xffffff); }
BI(layer_background_get_alpha) { UNUSED; RtLayer *L = bg(vm, args[0]); *ret = rv_real(L ? L->bg_alpha : 1); }

/* tilemaps: element id is the layer id; tile data is width*height u32 */
BI(layer_tilemap_get_id) { UNUSED; RtLayer *L = layer_arg(vm, args[0]); *ret = rv_real(L && L->type == 4 ? L->id : -1); }
static uint32_t *tile_at_pixel(VM *vm, RValue tm, double x, double y, RtLayer **out)
{
	RtLayer *L = layer_find(vm, (int32_t)rv_to_int(tm));
	*out = L;
	if (!L || !L->tiles)
		return NULL;
	/* Pizza Tower uses 32x32 tiles */
	int cx = (int)floor((x - L->x) / 32), cy = (int)floor((y - L->y) / 32);
	if (cx < 0 || cy < 0 || cx >= L->tiles_w || cy >= L->tiles_h)
		return NULL;
	return &L->tiles[cy * L->tiles_w + cx];
}
BI(tilemap_get_at_pixel) { UNUSED; RtLayer *L; uint32_t *t = tile_at_pixel(vm, args[0], R(1), R(2), &L); *ret = rv_real(t ? *t : -1); }
BI(tilemap_set_at_pixel) { UNUSED; RtLayer *L; uint32_t *t = tile_at_pixel(vm, args[0], R(2), R(3), &L); if (t) *t = (uint32_t)I(1); *ret = rv_bool(t != NULL); }
BI(tilemap_get)
{
	UNUSED;
	RtLayer *L = layer_find(vm, (int32_t)I(0));
	int64_t x = I(1), y = I(2);
	*ret = rv_real(L && L->tiles && x >= 0 && y >= 0 && x < L->tiles_w && y < L->tiles_h ? L->tiles[y * L->tiles_w + x] : -1);
}
BI(tilemap_get_cell_x_at_pixel) { UNUSED; RtLayer *L = layer_find(vm, (int32_t)I(0)); *ret = rv_real(L ? floor((R(1) - L->x) / 32) : -1); }
BI(tilemap_get_cell_y_at_pixel) { UNUSED; RtLayer *L = layer_find(vm, (int32_t)I(0)); *ret = rv_real(L ? floor((R(2) - L->y) / 32) : -1); }
BI(tilemap_get_tile_width) { UNUSED; *ret = rv_real(32); }
BI(tilemap_get_tile_height) { UNUSED; *ret = rv_real(32); }
BI(tilemap_get_tileset) { UNUSED; RtLayer *L = layer_find(vm, (int32_t)I(0)); *ret = rv_real(L ? L->tileset : -1); }
BI(tile_get_index) { UNUSED; *ret = rv_real(I(0) & 0x7ffff); }
BI(tile_set_empty) { UNUSED; *ret = rv_real(I(0) & ~0x7ffffLL); }

/* legacy tile and sprite elements on asset layers: not tracked yet */
BI(zero) { UNUSED; *ret = rv_real(0); }
BI(minus_one) { UNUSED; *ret = rv_real(-1); }
BI(nothing) { UNUSED; *ret = rv_undef(); }
BI(true_) { UNUSED; *ret = rv_bool(true); }
BI(false_) { UNUSED; *ret = rv_bool(false); }
BI(empty_string) { UNUSED; *ret = rv_str(""); }

/* ------------------------------------------------- display (fixed values) */

BI(display_get_width) { UNUSED; *ret = rv_real(960); }
BI(display_get_height) { UNUSED; *ret = rv_real(544); }
BI(display_get_dpi_x) { UNUSED; *ret = rv_real(220); }
BI(window_get_caption) { UNUSED; *ret = rv_str("Pizza Tower"); }
BI(os_get_language) { UNUSED; *ret = rv_str("en"); }
BI(os_get_region) { UNUSED; *ret = rv_str("US"); }
BI(parameter_count) { UNUSED; *ret = rv_real(0); }
BI(application_get_position)
{
	UNUSED;
	GMArray *a = arr_new(4);
	arr_set(a, 0, rv_real(0)); arr_set(a, 1, rv_real(0));
	arr_set(a, 2, rv_real(g_win_w)); arr_set(a, 3, rv_real(g_win_h));
	*ret = rv_array(a);
}
BI(texturegroup_get_textures) { UNUSED; *ret = rv_array(arr_new(0)); }

/* ---------------------------------------------------------------- input */

bool g_key_down[256], g_key_pressed[256], g_key_released[256];
extern int32_t g_keyboard_key;

void input_set_key(int key, bool down)
{
	if (key < 0 || key > 255 || g_key_down[key] == down)
		return;
	g_key_down[key] = down;
	if (down) {
		g_key_pressed[key] = true;
		g_keyboard_key = key;
	} else {
		g_key_released[key] = true;
	}
}

/* the left mouse button or a touch, as a place in the window (0..1); see mouse_events (instance.c) */
bool g_mouse_pressed;
double g_mouse_wx, g_mouse_wy;

void input_mouse_press(double wx, double wy)
{
	g_mouse_pressed = true;
	g_mouse_wx = wx;
	g_mouse_wy = wy;
}

/* Gamepads: slots 0-3 (XInput-style). Buttons are GameMaker's gp_* constants
 * (gp_face1 = 32769 ... gp_padr = 32784), axes gp_axislh..gp_axisrv = 32785..32788. */
#define PAD_SLOTS 4
#define GP_BASE 32769
#define GP_COUNT 16
#define GP_AXIS_BASE 32785
static bool pad_conn[PAD_SLOTS];
static bool pad_down[PAD_SLOTS][GP_COUNT], pad_pressed[PAD_SLOTS][GP_COUNT], pad_released[PAD_SLOTS][GP_COUNT];
static double pad_axis[PAD_SLOTS][4], pad_deadzone[PAD_SLOTS] = { 0.15, 0.15, 0.15, 0.15 };
static void (*pad_rumble)(int slot, double l, double r);

void input_pad_connect(int slot, bool connected)
{
	if (slot < 0 || slot >= PAD_SLOTS)
		return;
	pad_conn[slot] = connected;
	if (!connected) {
		memset(pad_down[slot], 0, sizeof pad_down[slot]);
		memset(pad_axis[slot], 0, sizeof pad_axis[slot]);
	}
}

void input_pad_button(int slot, int button, bool down)
{
	int b = button - GP_BASE;
	if (slot < 0 || slot >= PAD_SLOTS || b < 0 || b >= GP_COUNT || pad_down[slot][b] == down)
		return;
	pad_down[slot][b] = down;
	if (down)
		pad_pressed[slot][b] = true;
	else
		pad_released[slot][b] = true;
}

void input_pad_axis(int slot, int axis, double v)
{
	int a = axis - GP_AXIS_BASE;
	if (slot >= 0 && slot < PAD_SLOTS && a >= 0 && a < 4)
		pad_axis[slot][a] = v;
}

void input_pad_set_rumble(void (*fn)(int slot, double l, double r)) { pad_rumble = fn; }

static bool pad_query(bool (*arr)[GP_COUNT], int64_t slot, int64_t button)
{
	int b = (int)(button - GP_BASE);
	if (slot < 0 || slot >= PAD_SLOTS || !pad_conn[slot] || b < 0 || b >= GP_COUNT)
		return false;
	return arr[slot][b];
}

BI(gamepad_button_check) { UNUSED; *ret = rv_bool(pad_query(pad_down, I(0), I(1))); }
BI(gamepad_button_check_pressed) { UNUSED; *ret = rv_bool(pad_query(pad_pressed, I(0), I(1))); }
BI(gamepad_button_check_released) { UNUSED; *ret = rv_bool(pad_query(pad_released, I(0), I(1))); }
BI(gamepad_axis_value)
{
	UNUSED;
	int64_t s = I(0), a = I(1) - GP_AXIS_BASE;
	double v = 0;
	if (s >= 0 && s < PAD_SLOTS && pad_conn[s] && a >= 0 && a < 4) {
		v = pad_axis[s][a];
		if (fabs(v) < pad_deadzone[s])
			v = 0;
	}
	*ret = rv_real(v);
}
BI(gamepad_is_connected) { UNUSED; int64_t s = I(0); *ret = rv_bool(s >= 0 && s < PAD_SLOTS && pad_conn[s]); }
BI(gamepad_get_device_count) { UNUSED; *ret = rv_real(PAD_SLOTS); }
BI(gamepad_set_axis_deadzone)
{
	UNUSED;
	int64_t s = I(0);
	if (s >= 0 && s < PAD_SLOTS)
		pad_deadzone[s] = R(1);
	*ret = rv_undef();
}
BI(gamepad_set_vibration)
{
	UNUSED;
	int64_t s = I(0);
	if (pad_rumble && s >= 0 && s < PAD_SLOTS && pad_conn[s])
		pad_rumble((int)s, R(1), R(2));
	*ret = rv_undef();
}

void input_end_frame(void)
{
	memset(g_key_pressed, 0, sizeof(g_key_pressed));
	memset(g_key_released, 0, sizeof(g_key_released));
	memset(pad_pressed, 0, sizeof(pad_pressed));
	memset(pad_released, 0, sizeof(pad_released));
}

VM *g_vm_for_log;   /* set by the frontend, for diagnostics */

static bool key_query(bool *arr, int64_t k)
{
	static bool logged[1024];
	static int log_keys = -1;   /* getenv once: it was a noticeable cost per call */
	if (log_keys < 0)
		log_keys = getenv("PT_LOG_KEYS") != NULL;
	if (log_keys && k >= 0 && k < 1024 && !logged[k]) {
		logged[k] = true;
		int c = vm_current_code();
		fprintf(stderr, "[input] game polls key %lld (in %s)\n", (long long)k,
			c >= 0 ? g_vm_for_log->data->code[c].name : "?");
	}
	if (k == 1) {   /* vk_anykey */
		for (int i = 2; i < 256; i++)
			if (arr[i]) return true;
		return false;
	}
	if (k == 0) {   /* vk_nokey */
		for (int i = 2; i < 256; i++)
			if (arr[i]) return false;
		return true;
	}
	return k > 1 && k < 256 && arr[k];
}

BI(keyboard_check) { UNUSED; *ret = rv_bool(key_query(g_key_down, I(0))); }
BI(keyboard_check_pressed) { UNUSED; *ret = rv_bool(key_query(g_key_pressed, I(0))); }
BI(keyboard_check_released) { UNUSED; *ret = rv_bool(key_query(g_key_released, I(0))); }

/* the six check builtins above without the call (native.c's input bindings): which 0..2
 * keyboard_check / _pressed / _released (a = key), 3..5 gamepad_button_check / _pressed /
 * _released (a = slot, b = button); the arguments converted as the builtins do */
bool input_check_rv(int which, RValue a, RValue b)
{
	switch (which) {
	case 0: return key_query(g_key_down, rv_to_int(a));
	case 1: return key_query(g_key_pressed, rv_to_int(a));
	case 2: return key_query(g_key_released, rv_to_int(a));
	case 3: return pad_query(pad_down, rv_to_int(a), rv_to_int(b));
	case 4: return pad_query(pad_pressed, rv_to_int(a), rv_to_int(b));
	case 5: return pad_query(pad_released, rv_to_int(a), rv_to_int(b));
	}
	return false;
}
BI(keyboard_key_release) { UNUSED; input_set_key((int)I(0), false); *ret = rv_undef(); }

/* ------------------------------------------- FMOD (audio.c plays the events from pt.snd) */

/* Without pt.snd (or for an unknown event) instances get ids that audio.c never accepts (low 12
 * bits 0), so the game still sees distinct non-zero ids, as with the old silent stubs. */
static uint32_t fake_fmod_instance = 1;

static int fmod_event(const char *path)
{
	int e = audio_event_find(path);
	static int warned, trace = -1;
	if (trace < 0)
		trace = getenv("PT_SOUND_TRACE") != NULL;   /* debug: log every event the game asks for */
	if (trace)
		fprintf(stderr, "[sound] %s\n", path);
	if (e < 0 && path[0] && warned < 20) {
		warned++;
		fprintf(stderr, "audio: no event %s\n", path);
	}
	return e;
}

static uint32_t HND(int argc, RValue *args, int i) { return (uint32_t)ARGI(argc, args, i); }
#define H(i) HND(argc, args, (i))

/* Sound instances made by game instances. The game never releases some of them (one
 * event:/sfx/enemies/charge per enemy, scr_initenemy): FMOD puts up with that, but the mixer's
 * 2048 were all taken after about three worlds, and from then on nothing new could play (no
 * collects, no steps; only sounds the player already held). So what an instance made is released
 * once the instance is gone. A global variable can still hold one (obj_player makes the
 * global.snd_* ones): those stay. Releasing lets a sound that still plays end by itself. */
typedef struct {
	int32_t owner;
	uint32_t h;
} SndOwned;
static SndOwned *snd_owned;
static int nsnd_owned, snd_owned_cap, snd_sweep_at = 1024;

static bool snd_in_global(VM *vm, uint32_t h)
{
	const VarMap *m = &vm->global->vars;
	for (int i = 0; i < m->cap; i++)
		if (m->keys[i] != -1 && m->vals[i].kind == VT_REAL && m->vals[i].r == (double)h)
			return true;
	return false;
}

/* at every room change, when the old room's instances are gone and the new one's, which can
 * have the same ids, are not there yet */
void fmod_release_orphans(VM *vm)
{
	int n = 0;
	for (int i = 0; i < nsnd_owned; i++) {
		SndOwned o = snd_owned[i];
		if (!inst_find(vm, o.owner) && !snd_in_global(vm, o.h))
			audio_release(o.h);   /* (nothing happens when the game did it itself) */
		else
			snd_owned[n++] = o;
	}
	nsnd_owned = n;
}

static void snd_own(VM *vm, uint32_t h)
{
	if (!h || !vm->self || vm->self->type != OBJ_INSTANCE)
		return;
	if (nsnd_owned >= snd_sweep_at) {   /* a room that keeps making enemies */
		fmod_release_orphans(vm);
		snd_sweep_at = nsnd_owned + 512 > 1024 ? nsnd_owned + 512 : 1024;
	}
	if (nsnd_owned == snd_owned_cap) {
		int cap = snd_owned_cap ? snd_owned_cap * 2 : 1024;
		SndOwned *p = realloc(snd_owned, sizeof *p * (size_t)cap);
		if (!p)
			return;
		snd_owned = p;
		snd_owned_cap = cap;
	}
	snd_owned[nsnd_owned++] = (SndOwned){ ((Instance *)vm->self)->id, h };
}

BI(fmod_event_create_instance)
{
	UNUSED;
	uint32_t h = audio_create(fmod_event(S(0)));
	snd_own(vm, h);
	*ret = rv_real(h ? h : (fake_fmod_instance++ << 12));
}
BI(fmod_event_get_length) { UNUSED; *ret = rv_real(audio_event_length_ms(fmod_event(S(0)))); }
BI(fmod_event_one_shot) { UNUSED; audio_oneshot(fmod_event(S(0)), 0, 0, 0); *ret = rv_undef(); }
BI(fmod_event_one_shot_3d)
{
	UNUSED;
	/* These are functions of the game's FMOD extension, and the PC runner calls a DLL function
	 * only with exactly the arguments it was declared with (PizzaTower.exe 0x1400ee75f): other
	 * calls do nothing. So the Noise Goblin's bow and the key door's "ok", called without a
	 * position, are never heard there (here they played at full volume). */
	*ret = rv_real(0);
	if (argc == 3)
		audio_oneshot(fmod_event(S(0)), 1, (float)R(1), (float)R(2));
}
BI(fmod_event_instance_play) { UNUSED; if (argc == 1) audio_start(H(0)); *ret = rv_undef(); }
static void bi_fmod_update_(VM *vm, RValue *ret, int argc, RValue *args) { (void)vm; (void)argc; (void)args; audio_update(); *ret = rv_undef(); }
/* second argument: stop at once (true) or let the event fade out */
BI(fmod_event_instance_stop) { UNUSED; if (argc == 2) audio_stop(H(0), B(1)); *ret = rv_undef(); }
BI(fmod_event_instance_release) { UNUSED; audio_release(H(0)); *ret = rv_undef(); }
BI(fmod_event_instance_is_playing) { UNUSED; *ret = rv_bool(audio_is_playing(H(0))); }
BI(fmod_event_instance_set_paused) { UNUSED; audio_set_paused(H(0), B(1)); *ret = rv_undef(); }
BI(fmod_event_instance_get_paused) { UNUSED; *ret = rv_bool(audio_get_paused(H(0))); }
BI(fmod_event_instance_set_paused_all) { UNUSED; audio_set_paused_all(B(0)); *ret = rv_undef(); }
BI(fmod_event_instance_set_parameter)
{
	UNUSED;
	audio_set_param(H(0), S(1), (float)R(2), argc > 3 && R(3) >= 0.5);
	*ret = rv_undef();
}
BI(fmod_event_instance_get_parameter) { UNUSED; *ret = rv_real(audio_get_param(H(0), S(1))); }
BI(fmod_event_instance_set_3d_attributes)
{
	UNUSED;
	audio_set_3d(H(0), (float)R(1), (float)R(2));
	*ret = rv_undef();
}
BI(fmod_event_instance_set_timeline_pos) { UNUSED; audio_set_timeline_ms(H(0), (int)I(1)); *ret = rv_undef(); }
BI(fmod_event_instance_get_timeline_pos) { UNUSED; *ret = rv_real(audio_get_timeline_ms(H(0))); }
BI(fmod_set_parameter) { UNUSED; audio_set_global(S(0), (float)R(1), argc > 2 && R(2) >= 0.5); *ret = rv_undef(); }
BI(fmod_get_parameter) { UNUSED; *ret = rv_real(audio_get_global(S(0))); }
BI(fmod_set_listener_attributes)
{
	UNUSED;
	if (I(0) == 0)
		audio_set_listener((float)R(1), (float)R(2));
	*ret = rv_undef();
}

const Builtin game_builtins[] = {
	REG(instance_create_depth), REG(instance_create_layer), REG(instance_destroy), REG(instance_exists),
	REG(instance_number), REG(instance_find), REG(instance_nearest), REG(instance_furthest),
	REG(instance_activate_all), REG(instance_deactivate_all), REG(instance_activate_object),
	REG(instance_deactivate_object), REG(place_meeting), REG(instance_place), REG(instance_place_list),
	REG(position_meeting), REG(collision_line), REG(collision_rectangle), REG(collision_line_list),
	REG(instance_position), REG(instance_position_list), REG(collision_point), REG(collision_point_list),
	REG(collision_rectangle_list), REG(collision_circle), REG(collision_circle_list),
	REG(collision_ellipse), REG(collision_ellipse_list),
	REG(distance_to_point), REG(distance_to_object), REG(move_towards_point), REG(move_snap),
	REG(event_inherited), REG(event_perform), REG(event_user),
	REG(object_get_name), REG(object_get_parent), REG(asset_get_index),
	REG(sprite_exists), REG(sprite_get_number), REG(sprite_get_width), REG(sprite_get_height),
	REG(sprite_get_xoffset), REG(sprite_get_yoffset), REG(sprite_get_name), REG(sprite_get_speed),
	REG(sprite_get_bbox_top), REG(sprite_get_bbox_bottom),
	REG(room_goto), REG(room_get_name), REG(game_end), REG(game_restart), REG(game_set_speed),
	REG(layer_get_id), REG(layer_exists), REG(layer_get_name), REG(layer_get_depth), REG(layer_depth),
	REG(layer_get_visible), REG(layer_set_visible), REG(layer_get_x), REG(layer_get_y), REG(layer_x),
	REG(layer_y), REG(layer_get_hspeed), REG(layer_get_vspeed), REG(layer_hspeed), REG(layer_vspeed),
	REG(layer_create), REG(layer_destroy), REG(layer_get_all),
	REG(layer_script_begin), REG(layer_script_end), REG(layer_force_draw_depth),
	REG(layer_background_get_id), REG(layer_background_exists), REG(layer_background_create),
	REG(layer_background_get_sprite), REG(layer_background_sprite), REG(layer_background_change),
	REG(layer_background_visible), REG(layer_background_alpha), REG(layer_background_blend),
	REG(layer_background_speed), REG(layer_background_index), REG(layer_background_htiled),
	REG(layer_background_vtiled), REG(layer_background_stretch), REG(layer_background_xscale),
	REG(layer_background_yscale), REG(layer_background_get_index), REG(layer_background_get_htiled),
	REG(layer_background_get_vtiled), REG(layer_background_get_stretch), REG(layer_background_get_xscale),
	REG(layer_background_get_yscale), REG(layer_background_get_blend), REG(layer_background_get_alpha),
	REG(layer_tilemap_get_id), REG(tilemap_get_at_pixel), REG(tilemap_set_at_pixel), REG(tilemap_get),
	REG(tilemap_get_cell_x_at_pixel), REG(tilemap_get_cell_y_at_pixel), REG(tilemap_get_tile_width),
	REG(tilemap_get_tile_height), REG(tilemap_get_tileset), REG(tile_get_index), REG(tile_set_empty),
	
	{ "sprite_duplicate", bi_minus_one }, REG(application_get_position),
	{ "texturegroup_get_textures", bi_texturegroup_get_textures },
	/* particles: not drawn yet */
	REG(display_get_width), REG(display_get_height), REG(display_get_dpi_x), REG(window_get_caption),
	{ "window_set_rectangle", bi_nothing }, { "window_has_focus", bi_true_ }, { "window_get_x", bi_zero },
	{ "window_get_y", bi_zero }, { "window_set_position", bi_nothing },
	{ "window_center", bi_nothing }, { "window_get_cursor", bi_zero }, { "window_set_cursor", bi_nothing },
	{ "window_handle", bi_zero }, { "window_mouse_get_x", bi_zero }, { "window_mouse_get_y", bi_zero },
	{ "display_mouse_get_x", bi_zero }, { "display_mouse_get_y", bi_zero },
	{ "display_reset", bi_nothing }, { "device_mouse_x_to_gui", bi_zero }, { "device_mouse_y_to_gui", bi_zero },
	{ "show_debug_overlay", bi_nothing }, { "screen_save", bi_nothing },
	REG(os_get_language), REG(os_get_region), REG(parameter_count), { "parameter_string", bi_empty_string },
	/* input: nothing pressed while headless */
	REG(keyboard_check), REG(keyboard_check_pressed), REG(keyboard_check_released),
	{ "keyboard_check_direct", bi_keyboard_check }, REG(keyboard_key_release), { "mouse_check_button", bi_false_ },
	{ "mouse_check_button_pressed", bi_false_ }, { "mouse_check_button_released", bi_false_ },
	{ "mouse_wheel_up", bi_false_ }, { "mouse_wheel_down", bi_false_ },
	REG(gamepad_button_check), REG(gamepad_button_check_pressed), REG(gamepad_button_check_released),
	REG(gamepad_axis_value), REG(gamepad_is_connected), REG(gamepad_get_device_count),
	REG(gamepad_set_vibration), REG(gamepad_set_axis_deadzone),
	/* audio: GameMaker's own audio is barely used; FMOD carries the sound */
	{ "audio_play_sound", bi_zero }, { "audio_stop_sound", bi_nothing }, { "audio_stop_all", bi_nothing },
	{ "audio_pause_sound", bi_nothing }, { "audio_resume_sound", bi_nothing }, { "audio_pause_all", bi_nothing },
	{ "audio_resume_all", bi_nothing }, { "audio_sound_gain", bi_nothing }, { "audio_sound_get_gain", bi_zero },
	{ "audio_sound_get_track_position", bi_zero }, { "audio_sound_set_track_position", bi_nothing },
	{ "audio_set_master_gain", bi_nothing }, { "audio_get_listener_count", bi_zero },
	{ "audio_get_listener_info", bi_nothing },
	{ "fmod_init", bi_true_ }, { "fmod_destroy", bi_nothing }, { "fmod_update", bi_fmod_update_ },
	{ "fmod_set_num_listeners", bi_nothing }, { "fmod_bank_load", bi_true_ },
	{ "fmod_bank_load_sample_data", bi_true_ }, REG(fmod_set_listener_attributes),
	REG(fmod_event_one_shot), REG(fmod_event_one_shot_3d),
	REG(fmod_event_create_instance), REG(fmod_event_instance_play),
	REG(fmod_event_instance_stop), REG(fmod_event_instance_release),
	REG(fmod_event_instance_is_playing), REG(fmod_event_instance_set_paused),
	REG(fmod_event_instance_get_paused), REG(fmod_event_instance_set_paused_all),
	REG(fmod_event_instance_set_parameter), REG(fmod_event_instance_get_parameter),
	REG(fmod_event_instance_set_3d_attributes), REG(fmod_event_instance_set_timeline_pos),
	REG(fmod_event_instance_get_timeline_pos), REG(fmod_event_get_length),
	REG(fmod_set_parameter), REG(fmod_get_parameter),
	/* platform extensions */
	{ "steam_initialised", bi_false_ }, { "steam_stats_ready", bi_false_ }, { "steam_update", bi_nothing },
	{ "steam_get_achievement", bi_false_ }, { "steam_set_achievement", bi_nothing },
	{ "steam_is_screenshot_requested", bi_false_ }, { "steam_send_screenshot", bi_nothing },
	{ "steam_utils_is_steam_running_on_steam_deck", bi_false_ },
	{ "gameframe_set_shadow", bi_nothing }, { "gameframe_get_shadow", bi_false_ },
	{ "gameframe_check_native_extension", bi_false_ }, { "gameframe_mouse_in_window_raw", bi_false_ },
	{ "gameframe_init_raw_raw", bi_zero }, { "gameframe_syscommand_raw", bi_nothing },
	{ "gameframe_get_monitors_1_raw", bi_zero }, { "gameframe_get_monitors_2", bi_nothing },
	{ "gameframe_get_double_click_time_raw", bi_zero }, { "gameframe_is_natively_minimized_raw", bi_false_ },
	{ "switch_get_operation_mode", bi_zero }, { "switch_controller_joycon_set_holdtype", bi_nothing },
	{ "switch_controller_set_supported_styles", bi_nothing },
	{ "switch_controller_support_set_singleplayer_only", bi_nothing },
	{ "switch_controller_support_set_player_min", bi_nothing },
	{ "switch_controller_support_set_player_max", bi_nothing },
	{ "switch_controller_support_show", bi_nothing },
	{ "switch_controller_support_get_selected_id", bi_zero },
	{ NULL, NULL }
};
