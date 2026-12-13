/* Instances, object events, rooms, layers and the per-frame event order. */
#include "gm.h"
#include "prof.h"
#include "audio.h"

void async_dispatch(VM *vm);

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------ objects */

unsigned g_inst_gen = 1;
uint32_t g_inst_serial;   /* last creation serial handed out */
static void obj_lists_add(VM *vm, Instance *in);
static void obj_lists_remove(VM *vm, Instance *in);

bool obj_is_child(VM *vm, int object, int ancestor)
{
	int guard = 0;
	while (object >= 0 && guard++ < 64) {
		if (object == ancestor)
			return true;
		object = vm->data->objects[object].parent;
	}
	return false;
}

static int find_event_code_walk(VM *vm, int object, int type, int sub, int *owner)
{
	int guard = 0;
	while (object >= 0 && guard++ < 64) {
		GMObjectDef *ob = &vm->data->objects[object];
		for (int i = 0; i < ob->nevents; i++) {
			if (ob->events[i].type == type && ob->events[i].sub == sub) {
				if (owner)
					*owner = object;
				return ob->events[i].code;
			}
		}
		object = ob->parent;
	}
	return -1;
}

/* (object, event) -> code lookups, cached: the frame loop asks for every instance's step,
 * draw and other events every frame, and the uncached lookup walks the object's event
 * list and those of all its parents. Object definitions never change at run time. */
typedef struct { uint64_t key; int code, owner; } EvCacheEnt;
static EvCacheEnt *ev_cache;
static unsigned ev_cache_cap, ev_cache_n;

static unsigned ev_hash(uint64_t key, unsigned cap)
{
	return (unsigned)((key * 0x9E3779B97F4A7C15ull) >> 32) & (cap - 1);
}

/* The events asked about for every instance every frame (alarms, steps, draws, other)
 * also have a direct table per object: 64 slots, each 0 (not looked up yet) or
 * (code + 2) | (owner + 1) << 16. */
#define EV_SLOTS 64
static uint32_t *ev_direct;
static int ev_direct_n;

static int ev_slot(int type, int sub)
{
	switch (type) {
	case EV_ALARM: return sub >= 0 && sub < 12 ? sub : -1;
	case EV_STEP: return sub >= 0 && sub < 3 ? 12 + sub : -1;
	case EV_DRAW: return sub == 0 ? 15 : sub >= 64 && sub < 80 ? 16 + (sub - 64) : -1;
	case EV_OTHER: return sub >= 0 && sub < 32 ? 32 + sub : -1;
	}
	return -1;
}

static int find_event_code_hashed(VM *vm, int object, int type, int sub, int *owner);

/* per object, a bit per direct slot that the object or an ancestor has an event for: most
 * objects have few of these events, and most lookups then end at one bit test */
static uint64_t *ev_mask;
static uint8_t *ev_mask_known;

static uint64_t object_ev_mask(VM *vm, int object)
{
	if (!ev_mask) {
		ev_mask = calloc(vm->data->nobjects, sizeof *ev_mask);
		ev_mask_known = calloc(vm->data->nobjects, 1);
	}
	if (!ev_mask_known[object]) {
		uint64_t m = 0;
		int o = object, guard = 0;
		while (o >= 0 && guard++ < 64) {
			GMObjectDef *ob = &vm->data->objects[o];
			for (int i = 0; i < ob->nevents; i++) {
				int sl = ev_slot(ob->events[i].type, ob->events[i].sub);
				if (sl >= 0)
					m |= 1ull << sl;
			}
			o = ob->parent;
		}
		ev_mask[object] = m;
		ev_mask_known[object] = 1;
	}
	return ev_mask[object];
}

static int find_event_code(VM *vm, int object, int type, int sub, int *owner)
{
	if (object < 0)
		return -1;
	int slot = ev_slot(type, sub);
	if (slot < 0 || object >= vm->data->nobjects || vm->data->ncode > 65000 || vm->data->nobjects > 65000)
		return find_event_code_hashed(vm, object, type, sub, owner);
	if (!(object_ev_mask(vm, object) >> slot & 1))
		return -1;
	if (!ev_direct) {
		ev_direct_n = vm->data->nobjects;
		ev_direct = calloc((size_t)ev_direct_n * EV_SLOTS, sizeof *ev_direct);
	}
	uint32_t *e = &ev_direct[(size_t)object * EV_SLOTS + slot];
	if (!*e) {
		int own = -1;
		int code = find_event_code_hashed(vm, object, type, sub, &own);
		*e = (uint32_t)(code + 2) | (uint32_t)(own + 1) << 16;
	}
	int code = (int)(*e & 0xffff) - 2;
	if (owner && code >= 0)
		*owner = (int)(*e >> 16) - 1;
	return code;
}

static int find_event_code_hashed(VM *vm, int object, int type, int sub, int *owner)
{
	if (object < 0)
		return -1;
	uint64_t key = ((uint64_t)(uint32_t)object << 32) | ((uint64_t)(uint8_t)type << 24) | ((uint32_t)sub & 0xffffff);
	if (ev_cache_cap) {
		for (unsigned h = ev_hash(key, ev_cache_cap);; h = (h + 1) & (ev_cache_cap - 1)) {
			EvCacheEnt *e = &ev_cache[h];
			if (!e->key)
				break;
			if (e->key == key + 1) {
				if (owner && e->code >= 0)
					*owner = e->owner;
				return e->code;
			}
		}
	}
	int own = -1;
	int code = find_event_code_walk(vm, object, type, sub, &own);
	if ((uint32_t)sub > 0xffffff)   /* doesn't fit the key: not cached */
		goto out;
	if ((ev_cache_n + 1) * 4 >= ev_cache_cap * 3) {
		unsigned ncap = ev_cache_cap ? ev_cache_cap * 2 : 1024;
		EvCacheEnt *n = calloc(ncap, sizeof(*n));
		for (unsigned i = 0; i < ev_cache_cap; i++) {
			if (!ev_cache[i].key)
				continue;
			unsigned h = ev_hash(ev_cache[i].key - 1, ncap);
			while (n[h].key)
				h = (h + 1) & (ncap - 1);
			n[h] = ev_cache[i];
		}
		free(ev_cache);
		ev_cache = n;
		ev_cache_cap = ncap;
	}
	{
		unsigned h = ev_hash(key, ev_cache_cap);
		while (ev_cache[h].key)
			h = (h + 1) & (ev_cache_cap - 1);
		ev_cache[h] = (EvCacheEnt){ key + 1, code, own };   /* key + 1: 0 marks an empty slot */
		ev_cache_n++;
	}
out:
	if (owner && code >= 0)
		*owner = own;
	return code;
}

bool object_has_event(VM *vm, int object, int type, int sub)
{
	return find_event_code(vm, object, type, sub, NULL) >= 0;
}

/* Runs event (type, sub) for an instance, looking it up from `object` upward. */
bool event_perform(VM *vm, Instance *inst, int object, int type, int sub)
{
	int owner = -1;
	int code = find_event_code(vm, object, type, sub, &owner);
	if (code < 0)
		return false;
	int so = vm->ev_object, st = vm->ev_type, ss = vm->ev_sub;
	int oet = vm->event_type, oen = vm->event_number;
	vm->ev_object = owner;
	vm->ev_type = type;
	vm->ev_sub = sub;
	vm->event_type = type;
	vm->event_number = sub;
	GMObject *other = vm->other ? vm->other : (GMObject *)inst;
	RValue r = vm_run_code(vm, code, (GMObject *)inst, other, 0, NULL);
	rv_release(r);
	vm->ev_object = so;
	vm->ev_type = st;
	vm->ev_sub = ss;
	vm->event_type = oet;
	vm->event_number = oen;
	return true;
}

bool event_inherited_call(VM *vm)
{
	if (vm->ev_object < 0 || !vm->self || vm->self->type != OBJ_INSTANCE)
		return false;
	int parent = vm->data->objects[vm->ev_object].parent;
	if (parent < 0)
		return false;
	return event_perform(vm, (Instance *)vm->self, parent, vm->ev_type, vm->ev_sub);
}

/* ---------------------------------------------------------- instances */

static Instance *inst_tail;   /* last instance in creation order, NULL = recompute */

static void id_table_put(VM *vm, Instance *in)
{
	int slot = in->id - 100000;
	if (slot < 0)
		return;
	if (slot >= vm->inst_cap) {
		int ncap = vm->inst_cap ? vm->inst_cap : 65536;
		while (ncap <= slot)
			ncap *= 2;
		vm->inst_by_slot = realloc(vm->inst_by_slot, ncap * sizeof(Instance *));
		memset(vm->inst_by_slot + vm->inst_cap, 0, (ncap - vm->inst_cap) * sizeof(Instance *));
		vm->inst_cap = ncap;
	}
	vm->inst_by_slot[slot] = in;
}

Instance *inst_find(VM *vm, int32_t id)
{
	int slot = id - 100000;
	if (slot < 0 || slot >= vm->inst_cap)
		return NULL;
	Instance *in = vm->inst_by_slot[slot];
	return (in && !in->destroyed) ? in : NULL;
}

Instance *inst_create(VM *vm, double x, double y, int object, int32_t id, bool run_create)
{
	GameData *gd = vm->data;
	if (object < 0 || object >= gd->nobjects) {
		vm_error(vm, "instance_create of bad object %d", object);
		return NULL;
	}
	GMObjectDef *ob = &gd->objects[object];
	Instance *in = calloc(1, sizeof(Instance));
	in->hdr.refs = 1;
	in->hdr.type = OBJ_INSTANCE;
	in->hdr.ctor = -1;
	in->id = id ? id : vm->next_id++;
	in->object_index = object;
	in->serial = ++g_inst_serial;
	in->active = true;
	in->visible = ob->visible;
	in->persistent = ob->persistent;
	in->solid = ob->solid;
	in->x = in->xstart = in->xprevious = x;
	in->y = in->ystart = in->yprevious = y;
	in->sprite_index = ob->sprite;
	in->mask_index = ob->mask;
	in->image_speed = 1;
	in->image_xscale = in->image_yscale = 1;
	in->image_alpha = 1;
	in->image_blend = 0xffffff;
	in->depth = ob->depth;
	in->layer = -1;
	in->gravity_direction = 270;
	for (int i = 0; i < MAX_ALARMS; i++)
		in->alarm[i] = -1;

	/* append to keep creation order */
	if (!inst_tail) {
		inst_tail = vm->instances;
		while (inst_tail && inst_tail->next_all)
			inst_tail = inst_tail->next_all;
	}
	if (inst_tail)
		inst_tail->next_all = in;
	else
		vm->instances = in;
	inst_tail = in;
	vm->ninstances++;
	obj_lists_add(vm, in);
	id_table_put(vm, in);

	if (run_create) {
		GMObject *oo = vm->other;
		vm->other = (GMObject *)in;
		event_perform(vm, in, object, EV_PRECREATE, 0);
		event_perform(vm, in, object, EV_CREATE, 0);
		vm->other = oo;
		in->created = true;
	}
	return in;
}

void inst_destroy(VM *vm, Instance *inst, bool run_event)
{
	if (!inst || inst->destroyed || inst->dying)
		return;
	inst->dying = true;
	if (run_event) {
		GMObject *oo = vm->other;
		vm->other = (GMObject *)inst;
		event_perform(vm, inst, inst->object_index, EV_DESTROY, 0);
		event_perform(vm, inst, inst->object_index, EV_CLEANUP, 0);
		vm->other = oo;
	}
	inst->destroyed = true;
	obj_lists_remove(vm, inst);
}

/* Frees destroyed instances that nothing references any more. */
static void reap_instances(VM *vm)
{
	col_geo_drain(vm);   /* the move queue must not keep instances freed below */
	inst_tail = NULL;
	Instance **pp = &vm->instances;
	while (*pp) {
		Instance *in = *pp;
		if (in->destroyed) {
			*pp = in->next_all;
			int slot = in->id - 100000;
			if (slot >= 0 && slot < vm->inst_cap && vm->inst_by_slot[slot] == in)
				vm->inst_by_slot[slot] = NULL;
			vm->ninstances--;
			/* still referenced from a struct or array: leave the memory alive */
			if (in->hdr.refs <= 1) {
				vm_map_free(&in->hdr.vars);
				free(in);
			} else {
				in->next_all = NULL;
			}
			continue;
		}
		pp = &in->next_all;
	}
}

/* Builds the list of targets for with / instance iteration. */
int inst_collect(VM *vm, RValue target, GMObject ***out)
{
	*out = NULL;
	if (target.kind == VT_OBJECT) {
		*out = malloc(sizeof(GMObject *));
		(*out)[0] = target.o;
		return target.o ? 1 : 0;
	}
	if (!rv_is_number(target))
		return 0;
	int64_t id = rv_to_int(target);
	if (id == -1 || id == -2 || id == -5 || id == -6) {   /* self, other, global */
		GMObject *o = vm_resolve_instance(vm, target);
		if (!o)
			return 0;
		*out = malloc(sizeof(GMObject *));
		(*out)[0] = o;
		return 1;
	}
	if (id >= 100000) {
		Instance *in = inst_find(vm, (int32_t)id);
		if (!in || !in->active)
			return 0;
		*out = malloc(sizeof(GMObject *));
		(*out)[0] = (GMObject *)in;
		return 1;
	}
	if (id != -3 && (id < 0 || id >= vm->data->nobjects))
		return 0;
	GMObject *const *view;
	int n = inst_view(vm, target, &view);
	GMObject **list = malloc((n ? n : 1) * sizeof(GMObject *));
	if (n)
		memcpy(list, view, n * sizeof(GMObject *));
	*out = list;
	return n;
}

/* inst_collect into buf when the list fits (cap entries), else into a new block; *out is
 * buf, a new block (the caller frees it) or NULL (n == 0, nothing taken) */
static GMObject **collect_into(GMObject **buf, int cap, int n)
{
	return n <= cap ? buf : malloc((size_t)n * sizeof(GMObject *));
}

int inst_collect_buf(VM *vm, RValue target, GMObject **buf, int cap, GMObject ***out)
{
	*out = NULL;
	if (target.kind == VT_OBJECT) {
		if (!target.o)
			return 0;
		GMObject **l = collect_into(buf, cap, 1);
		l[0] = target.o;
		*out = l;
		return 1;
	}
	if (!rv_is_number(target))
		return 0;
	int64_t id = rv_to_int(target);
	if (id == -1 || id == -2 || id == -5 || id == -6) {   /* self, other, global */
		GMObject *o = vm_resolve_instance(vm, target);
		if (!o)
			return 0;
		GMObject **l = collect_into(buf, cap, 1);
		l[0] = o;
		*out = l;
		return 1;
	}
	if (id >= 100000) {
		Instance *in = inst_find(vm, (int32_t)id);
		if (!in || !in->active)
			return 0;
		GMObject **l = collect_into(buf, cap, 1);
		l[0] = (GMObject *)in;
		*out = l;
		return 1;
	}
	if (id != -3 && (id < 0 || id >= vm->data->nobjects))
		return 0;
	GMObject *const *view;
	int n = inst_view(vm, target, &view);
	if (!n)
		return 0;
	GMObject **l = collect_into(buf, cap, n);
	memcpy(l, view, (size_t)n * sizeof(GMObject *));
	*out = l;
	return n;
}

/* Per-object lists of live, active instances (the object and its children, in instance
 * order), rebuilt only when g_inst_gen moves. Slot nobjects holds "all" (-3). Every
 * place_meeting / instance_place used to walk the whole instance list and each instance's
 * parent chain; on the Vita that was the largest single cost in a level. */
typedef struct { unsigned gen; int n, cap; GMObject **list; } ObjList;
static ObjList *obj_lists;
static int nobj_lists;
static VM *obj_lists_vm;

int inst_view(VM *vm, RValue target, GMObject *const **out)
{
	static GMObject *single;
	*out = NULL;
	if (!rv_is_number(target) || target.kind == VT_OBJECT) {
		GMObject **l;
		int n = inst_collect(vm, target, &l);   /* struct/instance refs: 0 or 1 entries */
		single = n ? l[0] : NULL;
		free(l);
		*out = &single;
		return n;
	}
	int64_t id = rv_to_int(target);
	if (id < 0 && id != -3) {
		GMObject *o = (id == -1 || id == -2 || id == -5 || id == -6) ? vm_resolve_instance(vm, target) : NULL;
		single = o;
		*out = &single;
		return o ? 1 : 0;
	}
	if (id >= 100000) {
		Instance *in = inst_find(vm, (int32_t)id);
		single = (GMObject *)in;
		*out = &single;
		return (in && in->active && !in->destroyed) ? 1 : 0;
	}
	if (id >= vm->data->nobjects)
		return 0;
	if (obj_lists_vm != vm || !obj_lists) {
		free(obj_lists);
		nobj_lists = vm->data->nobjects + 1;
		obj_lists = calloc(nobj_lists, sizeof(ObjList));
		obj_lists_vm = vm;
	}
	int slot_i = id == -3 ? vm->data->nobjects : (int)id;
	ObjList *L = &obj_lists[slot_i];
	if (L->gen != g_inst_gen || !L->list) {
		L->n = 0;
		for (Instance *in = vm->instances; in; in = in->next_all) {
			if (in->destroyed || !in->active)
				continue;
			if (id != -3 && !obj_is_child(vm, in->object_index, (int)id))
				continue;
			if (L->n == L->cap) {
				L->cap = L->cap ? L->cap * 2 : 16;
				L->list = realloc(L->list, L->cap * sizeof(GMObject *));
			}
			L->list[L->n++] = (GMObject *)in;
		}
		if (!L->list)
			L->list = malloc(sizeof(GMObject *));
		L->gen = g_inst_gen;
	}
	*out = L->list;
	return L->n;
}

/* Instance creation and destruction keep the lists that are already built up to date
 * (the object's, its ancestors' and "all"); effects create and destroy instances all frame
 * long, and rebuilding every list each time walked all instances per lookup. Activation
 * changes and room changes still invalidate everything through g_inst_gen. */
static ObjList *valid_list(VM *vm, int slot)
{
	if (obj_lists_vm != vm || !obj_lists || slot < 0 || slot >= nobj_lists)
		return NULL;
	ObjList *L = &obj_lists[slot];
	return (L->list && L->gen == g_inst_gen) ? L : NULL;
}

/* Per event slot (ev_slot), the live, active instances whose object has that event, in
 * instance order: the "all" list filtered by the object's event mask, kept up to date the same
 * way. An instance's object never changes and object events are fixed, so a pass over it is
 * the pass over every instance minus those that would run nothing (most of the 470 in ruin_11:
 * blocks, tiles, triggers), without touching them. */
static ObjList ev_lists[EV_SLOTS];
static VM *ev_lists_vm;

/* GameMaker runs an event object by object, in object index order, and each object's
 * instances in creation order; instance order made a persistent instance (the player,
 * created at boot) always go first. obj_secretportalstart (287) must step before the player
 * (602) on a secret room's first frame and move it there, or the player's fall check sees the
 * previous room's y below this room and plays the technical difficulty respawn.
 * PT_INSTANCE_ORDER=1: the old order, to compare. */
static int obj_order(void)
{
	static int on = -1;
	if (on < 0)
		on = getenv("PT_INSTANCE_ORDER") == NULL;
	return on;
}

typedef struct { int obj, i; GMObject *p; } OrdKey;
static int cmp_ord(const void *a, const void *b)
{
	const OrdKey *x = a, *y = b;
	if (x->obj != y->obj)
		return x->obj < y->obj ? -1 : 1;
	return x->i < y->i ? -1 : x->i > y->i;
}

/* stable sort of an instance list by object index */
static void sort_by_object(GMObject **list, int n)
{
	if (n < 2 || !obj_order())
		return;
	int sorted = 1;
	for (int i = 1; i < n && sorted; i++)
		sorted = ((Instance *)list[i - 1])->object_index <= ((Instance *)list[i])->object_index;
	if (sorted)
		return;
	OrdKey *k = malloc(n * sizeof(OrdKey));
	for (int i = 0; i < n; i++)
		k[i] = (OrdKey){ ((Instance *)list[i])->object_index, i, list[i] };
	qsort(k, n, sizeof(OrdKey), cmp_ord);
	for (int i = 0; i < n; i++)
		list[i] = k[i].p;
	free(k);
}

static ObjList *ev_list_valid(VM *vm, int slot)
{
	ObjList *L = &ev_lists[slot];
	return (ev_lists_vm == vm && L->list && L->gen == g_inst_gen) ? L : NULL;
}

static const ObjList *event_list(VM *vm, int slot)
{
	if (ev_lists_vm != vm) {
		for (int s = 0; s < EV_SLOTS; s++)
			ev_lists[s].gen = 0;
		ev_lists_vm = vm;
	}
	ObjList *L = &ev_lists[slot];
	if (L->gen != g_inst_gen || !L->list) {
		GMObject *const *all;
		int n = inst_view(vm, rv_int(-3), &all);
		L->n = 0;
		for (int i = 0; i < n; i++) {
			Instance *in = (Instance *)all[i];
			if (!(object_ev_mask(vm, in->object_index) >> slot & 1))
				continue;
			if (L->n == L->cap) {
				L->cap = L->cap ? L->cap * 2 : 16;
				L->list = realloc(L->list, L->cap * sizeof(GMObject *));
			}
			L->list[L->n++] = all[i];
		}
		if (!L->list)
			L->list = malloc(sizeof(GMObject *));
		sort_by_object(L->list, L->n);
		L->gen = g_inst_gen;
	}
	return L;
}

static void ev_lists_add(VM *vm, Instance *in)
{
	if (ev_lists_vm != vm)
		return;
	uint64_t m = object_ev_mask(vm, in->object_index);
	for (int s = 0; m && s < EV_SLOTS; s++, m >>= 1) {
		ObjList *L;
		if (!(m & 1) || !(L = ev_list_valid(vm, s)))
			continue;
		if (L->n == L->cap) {
			L->cap = L->cap ? L->cap * 2 : 16;
			L->list = realloc(L->list, L->cap * sizeof(GMObject *));
		}
		/* after the last instance of its object (or of a lower one): object order, then
		 * creation order (instance order when that is off) */
		int at = L->n;
		if (obj_order())
			while (at > 0 && ((Instance *)L->list[at - 1])->object_index > in->object_index)
				at--;
		memmove(L->list + at + 1, L->list + at, (L->n - at) * sizeof(GMObject *));
		L->list[at] = (GMObject *)in;
		L->n++;
	}
}

static void ev_lists_remove(VM *vm, Instance *in)
{
	if (ev_lists_vm != vm)
		return;
	uint64_t m = object_ev_mask(vm, in->object_index);
	for (int s = 0; m && s < EV_SLOTS; s++, m >>= 1) {
		ObjList *L;
		if (!(m & 1) || !(L = ev_list_valid(vm, s)))
			continue;
		for (int i = L->n - 1; i >= 0; i--)
			if (L->list[i] == (GMObject *)in) {
				memmove(L->list + i, L->list + i + 1, (L->n - i - 1) * sizeof(GMObject *));
				L->n--;
				break;
			}
	}
}

/* the instances to visit for event (type, sub) with the "all" list's order and contents,
 * minus those whose object lacks the event; -1 when the event has no direct slot (or with
 * PT_NO_EVLISTS=1, to compare) */
int event_view(VM *vm, int type, int sub, GMObject *const **out)
{
	static int off = -1;
	if (off < 0)
		off = getenv("PT_NO_EVLISTS") != NULL;
	int slot = ev_slot(type, sub);
	if (slot < 0 || off)
		return -1;
	const ObjList *L = event_list(vm, slot);
	*out = L->list;
	return L->n;
}

static void obj_lists_add(VM *vm, Instance *in)
{
	int guard = 0;
	for (int o = in->object_index;; o = vm->data->objects[o].parent) {
		int slot = o >= 0 ? o : vm->data->nobjects;
		col_gen_bump(slot);
		ObjList *L = valid_list(vm, slot);
		if (L) {
			if (L->n == L->cap) {
				L->cap = L->cap ? L->cap * 2 : 16;
				L->list = realloc(L->list, L->cap * sizeof(GMObject *));
			}
			L->list[L->n++] = (GMObject *)in;   /* newest last: instance order */
			col_grid_add(vm, slot, in);
		}
		if (o < 0 || guard++ > 64)
			break;
	}
	ev_lists_add(vm, in);
}

static void obj_lists_remove(VM *vm, Instance *in)
{
	ev_lists_remove(vm, in);
	int guard = 0;
	for (int o = in->object_index;; o = vm->data->objects[o].parent) {
		int slot = o >= 0 ? o : vm->data->nobjects;
		col_gen_bump(slot);
		ObjList *L = valid_list(vm, slot);
		if (L) {
			for (int i = L->n - 1; i >= 0; i--)
				if (L->list[i] == (GMObject *)in) {
					memmove(L->list + i, L->list + i + 1, (L->n - i - 1) * sizeof(GMObject *));
					L->n--;
					col_grid_remove(vm, slot, in);
					break;
				}
		}
		if (o < 0 || guard++ > 64)
			break;
	}
}

/* Activation of a few instances (obj_cullingsystem switches some on and off every few
 * frames in the factory) moves just them in or out of the built lists and grids, as
 * creation and destruction do, instead of rebuilding every list, grid and the collision
 * cache's answers (g_inst_gen): an activated instance goes back to its place in instance
 * order. */
static void list_insert_ordered(ObjList *L, Instance *in)
{
	int lo = 0, hi = L->n;
	while (lo < hi) {
		int mid = (lo + hi) / 2;
		if (((Instance *)L->list[mid])->serial < in->serial)
			lo = mid + 1;
		else
			hi = mid;
	}
	if (lo < L->n && L->list[lo] == (GMObject *)in)
		return;
	if (L->n == L->cap) {
		L->cap = L->cap ? L->cap * 2 : 16;
		L->list = realloc(L->list, L->cap * sizeof(GMObject *));
	}
	memmove(L->list + lo + 1, L->list + lo, (L->n - lo) * sizeof(GMObject *));
	L->list[lo] = (GMObject *)in;
	L->n++;
}

void inst_lists_activated(VM *vm, Instance *in)
{
	int guard = 0;
	for (int o = in->object_index;; o = vm->data->objects[o].parent) {
		int slot = o >= 0 ? o : vm->data->nobjects;
		col_gen_bump(slot);
		ObjList *L = valid_list(vm, slot);
		if (L) {
			list_insert_ordered(L, in);
			col_grid_add(vm, slot, in);
		}
		if (o < 0 || guard++ > 64)
			break;
	}
	if (ev_lists_vm == vm) {
		uint64_t m = object_ev_mask(vm, in->object_index);
		for (int s = 0; m && s < EV_SLOTS; s++, m >>= 1) {
			ObjList *L;
			if ((m & 1) && (L = ev_list_valid(vm, s)))
				list_insert_ordered(L, in);
		}
	}
}

void inst_lists_deactivated(VM *vm, Instance *in)
{
	obj_lists_remove(vm, in);
}

/* ------------------------------------------------------------ collision */

/* -------------------------------------------------------------- layers */

/* layer lookups by id come for every instance in every draw event: remember where each
 * id was found (checked on use, so deletes and moves are safe) */
static unsigned g_layers_gen;   /* bumped when the layer list is reset (room change) */

RtLayer *layer_find(VM *vm, int32_t id)
{
	static int memo[64];
	int *m = &memo[(uint32_t)id & 63];
	if (*m < vm->nlayers && vm->layers[*m].id == id && !vm->layers[*m].deleted)
		return &vm->layers[*m];
	for (int i = 0; i < vm->nlayers; i++)
		if (vm->layers[i].id == id && !vm->layers[i].deleted) {
			*m = i;
			return &vm->layers[i];
		}
	return NULL;
}

RtLayer *layer_find_name(VM *vm, const char *name)
{
	/* the first layer with the name: layers are only appended until the list is reset */
	static const char *memo_name;
	static int memo_i;
	static unsigned memo_gen;
	if (name == memo_name && memo_gen == g_layers_gen && memo_i < vm->nlayers && !vm->layers[memo_i].deleted && vm->layers[memo_i].name &&
	    strcmp(vm->layers[memo_i].name, name) == 0)
		return &vm->layers[memo_i];
	for (int i = 0; i < vm->nlayers; i++)
		if (!vm->layers[i].deleted && vm->layers[i].name && strcmp(vm->layers[i].name, name) == 0) {
			memo_name = name;
			memo_i = i;
			memo_gen = g_layers_gen;
			return &vm->layers[i];
		}
	return NULL;
}

RtLayer *layer_new(VM *vm, double depth, const char *name)
{
	if (vm->nlayers == vm->cap_layers) {
		vm->cap_layers = vm->cap_layers ? vm->cap_layers * 2 : 32;
		vm->layers = realloc(vm->layers, vm->cap_layers * sizeof(RtLayer));
	}
	RtLayer *L = &vm->layers[vm->nlayers++];
	memset(L, 0, sizeof(*L));
	L->id = vm->next_layer_id++;
	L->name = strdup(name ? name : "");
	L->depth = depth;
	L->visible = true;
	L->bg_sprite = -1;
	L->tileset = -1;
	L->bg_alpha = 1;
	L->bg_blend = 0xffffff;
	L->script_begin = L->script_end = -1;
	return L;
}

static void layers_clear(VM *vm)
{
	for (int i = 0; i < vm->nlayers; i++) {
		free(vm->layers[i].name);
		free(vm->layers[i].tiles);
		free(vm->layers[i].sprites);
		free(vm->layers[i].ltiles);
	}
	vm->nlayers = 0;
	g_layers_gen++;
}

static uint32_t fu32(VM *vm, uint32_t o) { uint32_t v; memcpy(&v, vm->data->file + o, 4); return v; }
static float ff32(VM *vm, uint32_t o) { float v; memcpy(&v, vm->data->file + o, 4); return v; }

static void layers_load(VM *vm, Room *r)
{
	layers_clear(vm);
	int32_t max_id = 0;
	for (int i = 0; i < r->nlayers; i++) {
		RoomLayer *RL = &r->layers[i];
		RtLayer *L = layer_new(vm, RL->depth, RL->name);
		L->id = RL->id;
		if (RL->id > max_id)
			max_id = RL->id;
		L->type = RL->type;
		L->visible = RL->visible;
		L->x = RL->x;
		L->y = RL->y;
		L->hspeed = RL->hspeed;
		L->vspeed = RL->vspeed;
		uint32_t d = RL->data;
		if (getenv("PT_LOG_LAYERS"))   /* debug */
			vm_log("[layers] %s type %d depth %d x %g y %g speed %g %g", RL->name ? RL->name : "?", RL->type,
			       RL->depth, (double)RL->x, (double)RL->y, (double)RL->hspeed, (double)RL->vspeed);
		if (RL->type == 1) {
			/* visible, foreground, sprite, htiled, vtiled, stretch, colour (ABGR),
			 * first frame, animation speed, speed type */
			L->bg_visible = fu32(vm, d) != 0;
			L->bg_sprite = (int32_t)fu32(vm, d + 8);
			L->bg_htiled = fu32(vm, d + 12) != 0;
			L->bg_vtiled = fu32(vm, d + 16) != 0;
			L->bg_stretch = fu32(vm, d + 20) != 0;
			uint32_t col = fu32(vm, d + 24);
			L->bg_blend = col & 0xffffff;
			L->bg_alpha = (col >> 24) / 255.0;
			L->bg_index = ff32(vm, d + 28);
			L->bg_speed = ff32(vm, d + 32);
			L->bg_speed_type = (int)fu32(vm, d + 36);
			if (getenv("PT_LOG_LAYERS")) {   /* debug: a room's background layers */
				Sprite *ls = L->bg_sprite >= 0 && L->bg_sprite < vm->data->nsprites ? &vm->data->sprites[L->bg_sprite] : NULL;
				vm_log("[layer] %s depth %d sprite %s %dx%d tiled %d/%d stretch %d colour %06x alpha %.2f",
				       RL->name ? RL->name : "?", RL->depth, ls ? ls->name : "-", ls ? ls->width : 0, ls ? ls->height : 0,
				       L->bg_htiled, L->bg_vtiled, L->bg_stretch, L->bg_blend, L->bg_alpha);
			}
		} else if (RL->type == 3) {
			/* asset layer: legacy tiles, then sprites */
			uint32_t tl = fu32(vm, d), sl = fu32(vm, d + 4);
			int nt = tl ? (int)fu32(vm, tl) : 0, ns = sl ? (int)fu32(vm, sl) : 0;
			L->ltiles = calloc(nt ? nt : 1, sizeof(LayerTile));
			for (int k = 0; k < nt; k++) {
				uint32_t q = fu32(vm, tl + 4 + k * 4);
				LayerTile *t = &L->ltiles[L->nltiles++];
				t->x = (int32_t)fu32(vm, q);
				t->y = (int32_t)fu32(vm, q + 4);
				t->sprite = (int32_t)fu32(vm, q + 8);
				t->left = fu32(vm, q + 12);
				t->top = fu32(vm, q + 16);
				t->w = fu32(vm, q + 20);
				t->h = fu32(vm, q + 24);
				t->id = 0;
				t->sx = ff32(vm, q + 36);
				t->sy = ff32(vm, q + 40);
				uint32_t col = fu32(vm, q + 44);
				t->blend = col & 0xffffff;
				t->alpha = (col >> 24) / 255.0;
				t->visible = true;
			}
			L->sprites = calloc(ns ? ns : 1, sizeof(LayerSprite));
			for (int k = 0; k < ns; k++) {
				uint32_t q = fu32(vm, sl + 4 + k * 4);
				LayerSprite *e = &L->sprites[L->nsprites++];
				uint32_t np = fu32(vm, q);
				e->name = np ? (const char *)vm->data->file + np : "";
				e->sprite = (int32_t)fu32(vm, q + 4);
				e->x = (int32_t)fu32(vm, q + 8);
				e->y = (int32_t)fu32(vm, q + 12);
				e->sx = ff32(vm, q + 16);
				e->sy = ff32(vm, q + 20);
				uint32_t col = fu32(vm, q + 24);
				e->blend = col & 0xffffff;
				e->alpha = (col >> 24) / 255.0;
				e->speed = ff32(vm, q + 28);
				e->speed_type = fu32(vm, q + 32);
				e->index = ff32(vm, q + 36);
				e->angle = ff32(vm, q + 40);
				e->visible = true;
			}
			draw_layer_loaded(L);
		} else if (RL->type == 4) {
			L->tileset = (int32_t)fu32(vm, d);
			L->tiles_w = fu32(vm, d + 4);
			L->tiles_h = fu32(vm, d + 8);
			int n = L->tiles_w * L->tiles_h;
			L->tiles = malloc((n ? n : 1) * 4);
			memcpy(L->tiles, vm->data->file + d + 12, n * 4);
		}
	}
	vm->next_layer_id = max_id + 1;
}

/* Layer of each room instance id, from the instance layers' id lists. */
static RtLayer *layer_of_room_inst(VM *vm, Room *r, int32_t id)
{
	for (int i = 0; i < r->nlayers; i++) {
		RoomLayer *RL = &r->layers[i];
		if (RL->type != 2)
			continue;
		uint32_t n = fu32(vm, RL->data);
		for (uint32_t k = 0; k < n; k++)
			if ((int32_t)fu32(vm, RL->data + 4 + k * 4) == id)
				return layer_find(vm, RL->id);
	}
	return NULL;
}

/* --------------------------------------------------------------- rooms */

/* whether any object at all has event (type, sub): object events never change, so a held key
 * (EV_KEYBOARD for it and for vk_anykey, every frame) no longer walks every instance for an
 * event no object has (470 hash lookups a pass in ruin_11) */
bool event_anyone(VM *vm, int type, int sub)
{
	static uint8_t *known;   /* per type: 256 subs, bit 0 known, bit 1 someone has it */
	if (type < 0 || type >= 16 || sub < 0 || sub >= 256)
		return true;
	if (!known) {
		known = calloc(16 * 256, 1);
		GameData *gd = vm->data;
		for (int o = 0; o < gd->nobjects; o++)
			for (int i = 0; i < gd->objects[o].nevents; i++) {
				int t = gd->objects[o].events[i].type, s = gd->objects[o].events[i].sub;
				if (t >= 0 && t < 16 && s >= 0 && s < 256)
					known[t * 256 + s] = 2;
			}
		for (int t = 0; t < 16; t++)
			for (int s = 0; s < 256; s++)
				known[t * 256 + s] |= 1;
	}
	return known[type * 256 + sub] & 2;
}

void event_for_all(VM *vm, int type, int sub)
{
	if (!event_anyone(vm, type, sub))
		return;
	/* snapshot so instances created during the event don't run it this time; only those
	 * whose object has the event, when it has a direct slot (the rest would run nothing) */
	GMObject **list;
	GMObject *const *view;
	int n = event_view(vm, type, sub, &view);
	if (n >= 0) {
		list = malloc((n ? n : 1) * sizeof(GMObject *));
		if (n)
			memcpy(list, view, n * sizeof(GMObject *));
	} else {
		n = inst_collect(vm, rv_int(-3), &list);
		sort_by_object(list, n);
	}
	for (int i = 0; i < n; i++) {
		Instance *in = (Instance *)list[i];
		if (in->destroyed || !in->active)
			continue;
		GMObject *oo = vm->other;
		vm->other = (GMObject *)in;
		event_perform(vm, in, in->object_index, type, sub);
		vm->other = oo;
	}
	free(list);
}

/* Room start goes object by object, so an instance created during it (by a lower object's room
 * start) still gets its own when the pass reaches its object. obj_stick_forsale (60) counts on
 * that: it creates the paid boss door (578), whose room start places the door's background.
 * PT_LOG_ROOMSTART=1 lists the instances this concerns. */
static void room_start_event(VM *vm)
{
	static int log = -1;
	if (log < 0)
		log = getenv("PT_LOG_ROOMSTART") != NULL;
	GMObject **list;
	int n = inst_collect(vm, rv_int(-3), &list);
	sort_by_object(list, n);
	for (int i = 0; i < n; i++) {
		Instance *in = (Instance *)list[i];
		if (in->destroyed || !in->active)
			continue;
		uint32_t before = g_inst_serial;
		int obj = in->object_index;
		GMObject *oo = vm->other;
		vm->other = (GMObject *)in;
		event_perform(vm, in, obj, EV_OTHER, 4);
		vm->other = oo;
		if (g_inst_serial == before)
			continue;
		for (Instance *c = vm->instances; c; c = c->next_all) {
			if (c->serial <= before || c->destroyed)
				continue;
			bool later = c->object_index > obj;
			if (log && find_event_code_hashed(vm, c->object_index, EV_OTHER, 4, NULL) >= 0)
				vm_log("[roomstart] %s created by %s: %s", vm->data->objects[c->object_index].name,
				       vm->data->objects[obj].name, later ? "runs" : "already passed");
			if (!later)
				continue;
			list = realloc(list, (n + 1) * sizeof(GMObject *));
			int at = n;
			while (at > i + 1 && ((Instance *)list[at - 1])->object_index > c->object_index)
				at--;
			memmove(list + at + 1, list + at, (n - at) * sizeof(GMObject *));
			list[at] = (GMObject *)c;
			n++;
		}
	}
	free(list);
}

void (*g_room_hook)(const char *name);   /* debug: told before a room is loaded */

static void load_room(VM *vm, int room)
{
	GameData *gd = vm->data;
	Room *r = &gd->rooms[room];
	if (g_room_hook)
		g_room_hook(r->name);
	vm->room = room;
	vm->room_width = r->width;
	vm->room_height = r->height;
	if (r->speed > 0)
		vm->room_speed = r->speed;
	layers_load(vm, r);
	draw_room_start(vm, r);

	/* persistent instances move to the new room's layers by depth */
	for (Instance *in = vm->instances; in; in = in->next_all)
		in->layer = -1;

	Instance **created = malloc((r->ninsts ? r->ninsts : 1) * sizeof(Instance *));
	int ncreated = 0;
	for (int i = 0; i < r->ninsts; i++) {
		RoomInst *ri = &r->insts[i];
		if (inst_find(vm, ri->id))
			continue;   /* a persistent instance already has this id */
		Instance *in = inst_create(vm, ri->x, ri->y, ri->object, ri->id, false);
		if (!in)
			continue;
		in->image_xscale = ri->sx;
		in->image_yscale = ri->sy;
		in->image_angle = ri->rotation;
		in->image_speed = ri->image_speed;
		in->image_index = ri->image_index;
		in->image_blend = ri->color & 0xffffff;
		in->image_alpha = ((ri->color >> 24) & 0xff) / 255.0;
		RtLayer *L = layer_of_room_inst(vm, r, ri->id);
		if (L) {
			in->layer = L->id;
			in->depth = L->depth;
		}
		created[ncreated++] = in;
	}
	for (int i = 0; i < ncreated; i++) {
		Instance *in = created[i];
		RoomInst *ri = NULL;
		for (int k = 0; k < r->ninsts; k++)
			if (r->insts[k].id == in->id)
				ri = &r->insts[k];
		GMObject *oo = vm->other;
		vm->other = (GMObject *)in;
		if (ri && ri->pre_create_code >= 0)
			rv_release(vm_run_code(vm, ri->pre_create_code, (GMObject *)in, (GMObject *)in, 0, NULL));
		event_perform(vm, in, in->object_index, EV_PRECREATE, 0);
		event_perform(vm, in, in->object_index, EV_CREATE, 0);
		if (ri && ri->creation_code >= 0 && !in->destroyed)
			rv_release(vm_run_code(vm, ri->creation_code, (GMObject *)in, (GMObject *)in, 0, NULL));
		in->created = true;
		vm->other = oo;
	}
	free(created);

	if (r->creation_code >= 0)
		rv_release(vm_run_code(vm, r->creation_code, vm->global, vm->global, 0, NULL));
	if (vm->room_first) {
		vm->room_first = false;
		event_for_all(vm, EV_OTHER, 2);   /* game start */
	}
	room_start_event(vm);
	draw_prefetch_room(vm);
}

void room_goto(VM *vm, int room)
{
	if (room < 0 || room >= vm->data->nrooms) {
		vm_error(vm, "room_goto to bad room %d", room);
		return;
	}
	vm->next_room = room;
	vm->room_change = true;
}

static void do_room_change(VM *vm)
{
	vm->room_change = false;
	event_for_all(vm, EV_OTHER, 5);   /* room end */
	for (Instance *in = vm->instances; in; in = in->next_all) {
		if (!in->persistent && !in->destroyed) {
			GMObject *oo = vm->other;
			vm->other = (GMObject *)in;
			event_perform(vm, in, in->object_index, EV_CLEANUP, 0);
			vm->other = oo;
			in->destroyed = true;
		}
	}
	g_inst_gen++;
	reap_instances(vm);
	fmod_release_orphans(vm);
	load_room(vm, vm->next_room);
}

void game_start(VM *vm)
{
	GameData *gd = vm->data;
	uint32_t last_obj;
	memcpy(&last_obj, gd->file + 8 + 8 + 0x0c, 4);   /* GEN8 last instance id */
	vm->next_id = (int32_t)last_obj + 1;
	vm->room_first = true;
	vm->ev_object = -1;
	draw_init(vm);

	for (int i = 0; i < gd->nglobal_init; i++) {
		int code = gd->global_init_code[i];
		rv_release(vm_run_code(vm, code, vm->global, vm->global, 0, NULL));
	}
	vm->next_room = gd->nroom_order > 0 ? gd->room_order[0] : 0;
	load_room(vm, vm->next_room);
}

/* --------------------------------------------------------------- frame */

static void apply_motion(Instance *in)
{
	if (in->friction != 0 && in->speed != 0) {
		double sp = in->speed;
		sp = sp > 0 ? fmax(0, sp - in->friction) : fmin(0, sp + in->friction);
		in->speed = sp;
		in->hspeed = sp * cos(in->direction * M_PI / 180);
		in->vspeed = -sp * sin(in->direction * M_PI / 180);
	}
	if (in->gravity != 0) {
		in->hspeed += in->gravity * cos(in->gravity_direction * M_PI / 180);
		in->vspeed -= in->gravity * sin(in->gravity_direction * M_PI / 180);
		in->speed = sqrt(in->hspeed * in->hspeed + in->vspeed * in->vspeed);
		if (in->speed != 0)
			in->direction = fmod(atan2(-in->vspeed, in->hspeed) * 180 / M_PI + 360, 360);
	}
	if (in->hspeed != 0 || in->vspeed != 0) {
		in->x += in->hspeed;
		in->y += in->vspeed;
		inst_touch(in);
	}
}

static void collision_events(VM *vm)
{
	GMObject **list;
	int n = inst_collect(vm, rv_int(-3), &list);
	for (int i = 0; i < n; i++) {
		Instance *in = (Instance *)list[i];
		if (in->destroyed)
			continue;
		/* collect the collision events this object (or its parents) handles */
		for (int obj = in->object_index, guard = 0; obj >= 0 && guard < 64; obj = vm->data->objects[obj].parent, guard++) {
			GMObjectDef *ob = &vm->data->objects[obj];
			for (int e = 0; e < ob->nevents; e++) {
				if (ob->events[e].type != EV_COLLISION || in->destroyed)
					continue;
				int target = ob->events[e].sub;
				/* a child's collision event with the same object replaces the parent's (the
				 * parent's runs only through event_inherited): obj_escapecollect waits for
				 * Pizza Time, its parent obj_collect does not */
				bool overridden = false;
				for (int c = in->object_index, g2 = 0; c != obj && c >= 0 && g2 < 64 && !overridden;
				     c = vm->data->objects[c].parent, g2++) {
					GMObjectDef *cd = &vm->data->objects[c];
					for (int j = 0; j < cd->nevents; j++)
						if (cd->events[j].type == EV_COLLISION && cd->events[j].sub == target) {
							overridden = true;
							break;
						}
				}
				if (overridden)
					continue;
				/* the instances near this one (the collision grid), in instance order. An
				 * event can move anything, so once one has run, the rest of the loop takes
				 * the full list again: those after the one just handled that existed when
				 * the loop began, as the snapshot this loop used to take would have had. */
				uint32_t smax = g_inst_serial;
				double l, t, r, b;
				inst_bbox(vm, in, &l, &t, &r, &b);
				Instance **cand = NULL;
				int ccap = 0;
				int m = col_candidates(vm, rv_int(target), l, t, r, b, &cand, &ccap);
				bool full = col_grid_off();   /* the whole list already */
				for (int k = 0; k < m && !in->destroyed; k++) {
					Instance *o = cand[k];
					if (o == in || o->destroyed)
						continue;
					if (inst_overlap(vm, in, o)) {
						GMObject *oo = vm->other;
						vm->other = (GMObject *)o;
						event_perform(vm, in, obj, EV_COLLISION, target);
						vm->other = oo;
						if (!full) {
							full = true;
							uint32_t s0 = o->serial;
							GMObject **others;
							int mm = inst_collect(vm, rv_int(target), &others);
							m = 0;
							for (int j = 0; j < mm; j++) {
								Instance *x = (Instance *)others[j];
								if (x->hdr.type != OBJ_INSTANCE || x->serial <= s0 || x->serial > smax)
									continue;
								if (m == ccap) {
									ccap = ccap ? ccap * 2 : 16;
									cand = realloc(cand, ccap * sizeof *cand);
								}
								cand[m++] = x;
							}
							free(others);
							k = -1;
						}
					}
				}
				free(cand);
			}
		}
	}
	free(list);
}

static void animate(VM *vm)
{
	GMObject **list;
	int n = inst_collect(vm, rv_int(-3), &list);
	for (int i = 0; i < n; i++) {
		Instance *in = (Instance *)list[i];
		if (in->destroyed)
			continue;
		/* GameMaker counts the frames of an instance without a sprite too: the hub's TOTAL sign
		 * (obj_pigtotal) draws a sprite itself at its image_index */
		if (in->sprite_index < 0 || in->sprite_index >= vm->data->nsprites) {
			in->image_index += in->image_speed;
			continue;
		}
		Sprite *s = &vm->data->sprites[in->sprite_index];
		if (s->nframes <= 0)
			continue;
		double step = in->image_speed * (s->speed_type == 0 ? s->speed / vm->room_speed : s->speed);
		in->image_index += step;
		bool ended = false;
		if (in->image_index >= s->nframes) {
			in->image_index -= s->nframes * floor(in->image_index / s->nframes);
			ended = true;
		} else if (in->image_index < 0) {
			in->image_index += s->nframes * ceil(-in->image_index / s->nframes);
			ended = true;
		}
		if (ended) {
			GMObject *oo = vm->other;
			vm->other = (GMObject *)in;
			event_perform(vm, in, in->object_index, EV_OTHER, 7);
			vm->other = oo;
		}
	}
	free(list);
}

extern bool g_key_down[256], g_key_pressed[256], g_key_released[256];

static void keyboard_events(VM *vm)
{
	bool any_down = false, any_pressed = false, any_released = false;
	for (int k = 2; k < 256; k++) {
		any_down |= g_key_down[k];
		any_pressed |= g_key_pressed[k];
		any_released |= g_key_released[k];
	}
	if (!any_down && !any_pressed && !any_released) {
		event_for_all(vm, EV_KEYBOARD, 0);   /* vk_nokey */
		return;
	}
	for (int k = 2; k < 256; k++) {
		if (g_key_down[k]) event_for_all(vm, EV_KEYBOARD, k);
		if (g_key_pressed[k]) event_for_all(vm, EV_KEYPRESS, k);
		if (g_key_released[k]) event_for_all(vm, EV_KEYRELEASE, k);
	}
	if (any_down) event_for_all(vm, EV_KEYBOARD, 1);
	if (any_pressed) event_for_all(vm, EV_KEYPRESS, 1);
	if (any_released) event_for_all(vm, EV_KEYRELEASE, 1);
}

/* Mouse "left pressed" events, the only kind the game has: clicking the character on the title
 * screen hits him. mouse_x and mouse_y are only set for the event itself: nothing else here
 * has a pointer, and the game's window code should keep seeing one that never moves. */
extern bool g_mouse_pressed;
extern double g_mouse_wx, g_mouse_wy, g_mouse_x, g_mouse_y;
bool inst_has_point(VM *vm, Instance *in, double x, double y);   /* builtins_game.c */

static void mouse_events(VM *vm)
{
	if (!g_mouse_pressed)
		return;
	g_mouse_pressed = false;
	double x, y, w, h;
	if (!view_rect(0, &x, &y, &w, &h)) {
		x = y = 0;
		w = 960;
		h = 540;
	}
	double mx = x + g_mouse_wx * w, my = y + g_mouse_wy * h, ox = g_mouse_x, oy = g_mouse_y;
	GMObject **list;
	int n = inst_collect(vm, rv_int(-3), &list);
	for (int i = 0; i < n; i++) {
		Instance *in = (Instance *)list[i];
		if (in->destroyed || !in->active || find_event_code_hashed(vm, in->object_index, EV_MOUSE, 4, NULL) < 0 ||
		    !inst_has_point(vm, in, mx, my))
			continue;
		GMObject *oo = vm->other;
		vm->other = (GMObject *)in;
		g_mouse_x = mx;
		g_mouse_y = my;
		event_perform(vm, in, in->object_index, EV_MOUSE, 4);
		g_mouse_x = ox;
		g_mouse_y = oy;
		vm->other = oo;
	}
	free(list);
}

/* GameMaker changes room as soon as the event stage that asked for it is over: the later
 * step stages of that frame do not run in the old room. Pizza Tower relies on it. The rank
 * screen's alarm puts the player back at the hub gate and sets `room`. The player's step
 * event hides the player at (-100, -100) while the room is the rank room. Running that step
 * anyway left the hub black after every level. The frame is still drawn (old room), so
 * the screen always gets a picture. PT_LATE_ROOM_CHANGE=1 (debug) runs every stage, as before. */
/* per object: bit 0 it (or a parent) has the Other event "outside room" (0), bit 1 + v
 * "outside view v" (40 + v); bit 15 worked out */
static uint16_t *outside_mask;

/* GameMaker's "outside room" and "outside view" events: every step an instance's bounding
 * box (its position, without a sprite or mask) is wholly outside the room or the area a
 * visible view shows, run after motion and before collisions. They were missing: the
 * Vigilante fight's bullets (destroyed outside view 0) piled up until scr_pistolshoot's
 * instance_number limit stopped the plain shots, the taxi's room change never came, and
 * cows, enemies and projectiles that leave were never removed. PT_NO_OUTSIDE=1 turns them off. */
static void outside_events(VM *vm)
{
	static int off = -1;
	if (off < 0)
		off = getenv("PT_NO_OUTSIDE") != NULL;
	if (off)
		return;
	int want = event_anyone(vm, EV_OTHER, 0) ? 1 : 0;
	double vr[8][4];
	for (int v = 0; v < 8; v++)
		if (event_anyone(vm, EV_OTHER, 40 + v) && view_rect(v, &vr[v][0], &vr[v][1], &vr[v][2], &vr[v][3]))
			want |= 2 << v;
	if (!want)
		return;
	if (!outside_mask)
		outside_mask = calloc(vm->data->nobjects ? vm->data->nobjects : 1, sizeof *outside_mask);
	GMObject **list;
	int n = inst_collect(vm, rv_int(-3), &list);
	for (int i = 0; i < n; i++) {
		Instance *in = (Instance *)list[i];
		int o = in->object_index;
		if (in->destroyed || !in->active || o < 0 || o >= vm->data->nobjects)
			continue;
		if (!(outside_mask[o] & 0x8000)) {
			uint16_t m = 0x8000;
			if (find_event_code_hashed(vm, o, EV_OTHER, 0, NULL) >= 0)
				m |= 1;
			for (int v = 0; v < 8; v++)
				if (find_event_code_hashed(vm, o, EV_OTHER, 40 + v, NULL) >= 0)
					m |= 2 << v;
			outside_mask[o] = m;
		}
		int has = outside_mask[o] & want;
		if (!has)
			continue;
		double l, t, r, b;
		inst_bbox(vm, in, &l, &t, &r, &b);
		GMObject *oo = vm->other;
		vm->other = (GMObject *)in;
		if ((has & 1) && (r < 0 || l > vm->room_width || b < 0 || t > vm->room_height))
			event_perform(vm, in, o, EV_OTHER, 0);
		for (int v = 0; v < 8 && !in->destroyed; v++) {
			if (!(has & (2 << v)))
				continue;
			if (r < vr[v][0] || l > vr[v][0] + vr[v][2] || b < vr[v][1] || t > vr[v][1] + vr[v][3]) {
				inst_bbox(vm, in, &l, &t, &r, &b);   /* the room event may have moved it */
				if (r < vr[v][0] || l > vr[v][0] + vr[v][2] || b < vr[v][1] || t > vr[v][1] + vr[v][3])
					event_perform(vm, in, o, EV_OTHER, 40 + v);
			}
		}
		vm->other = oo;
	}
	free(list);
}

static bool room_change_now(VM *vm)
{
	static int late = -1;
	if (late < 0)
		late = getenv("PT_LATE_ROOM_CHANGE") != NULL;
	return vm->room_change && !late;
}

bool g_frame_drawn = true;

void game_frame(VM *vm)
{
	GMObject **list;
	int n;
	prof_stage(PS_BEGIN_STEP);
	/* GameMaker keeps the previous position at the start of the frame, so after the step
	 * events it says where an instance was before they moved it: obj_grindrail only
	 * catches a player whose y > yprevious (falling), and the player moves itself in its
	 * step (saved just before the built-in motion instead, rails never caught anyone) */
	n = inst_collect(vm, rv_int(-3), &list);
	for (int i = 0; i < n; i++) {
		Instance *in = (Instance *)list[i];
		in->xprevious = in->x;
		in->yprevious = in->y;
	}
	free(list);
	draw_layers_step(vm);
	event_for_all(vm, EV_STEP, 1);   /* begin step */
	if (room_change_now(vm))
		goto draw;
	prof_stage(PS_ALARMS);

	n = inst_collect(vm, rv_int(-3), &list);
	sort_by_object(list, n);
	for (int i = 0; i < n; i++) {
		Instance *in = (Instance *)list[i];
		/* an alarm event can deactivate its own instance (Pizza Tower's
		 * loading screen does); the later alarms then wait */
		for (int a = 0; a < MAX_ALARMS && !in->destroyed && in->active; a++) {
			if (in->alarm[a] > 0 && --in->alarm[a] == 0) {
				in->alarm[a] = -1;
				GMObject *oo = vm->other;
				vm->other = (GMObject *)in;
				event_perform(vm, in, in->object_index, EV_ALARM, a);
				vm->other = oo;
			}
		}
	}
	free(list);
	if (room_change_now(vm))
		goto draw;

	prof_stage(PS_STEP);
	keyboard_events(vm);
	if (room_change_now(vm))
		goto draw;
	mouse_events(vm);
	if (room_change_now(vm))
		goto draw;
	lsel_pre_step(vm);
	event_for_all(vm, EV_STEP, 0);   /* step */
	lsel_post_step(vm);
	if (room_change_now(vm))
		goto draw;
	prof_stage(PS_MOTION);

	n = inst_collect(vm, rv_int(-3), &list);
	for (int i = 0; i < n; i++) {
		Instance *in = (Instance *)list[i];
		apply_motion(in);
	}
	free(list);
	outside_events(vm);
	if (room_change_now(vm))
		goto draw;

	prof_stage(PS_COLLISION);
	collision_events(vm);
	if (room_change_now(vm))
		goto draw;
	prof_stage(PS_END_STEP);
	event_for_all(vm, EV_STEP, 2);   /* end step */
	if (room_change_now(vm))
		goto draw;
	async_dispatch(vm);
	prof_stage(PS_ANIMATE);
	animate(vm);
	particles_step();
	if (0) {
draw:		/* a room change cut the step stages short; async results still arrive */
		async_dispatch(vm);
	}
	prof_stage(PS_DRAW);
	/* A step that asks for another room is not drawn and nothing new is shown: the PC program
	 * leaves its main loop before the draw then (0x14013d0a3). Drawn, the rooms the game only
	 * passes through flashed up for a frame: Realtitlescreen, the old title level, on the way
	 * to the main menu. (A change asked for while drawing does not cut the drawing short.) */
	g_frame_drawn = !room_change_now(vm);
	if (g_frame_drawn)
		render_frame(vm);
	prof_stage(PS_REAP);
	reap_instances(vm);
	vm->frame++;

	prof_stage(PS_ROOM_CHANGE);
	if (vm->room_change)
		do_room_change(vm);
	/* the frame's sound starts begin together with its parameter changes, as at FMOD's update
	 * (the game's fmod_update does it too; this covers frames where its object is inactive) */
	audio_update();
	prof_stage(PS_OUTSIDE);
}
