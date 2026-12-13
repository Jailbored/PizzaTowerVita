/* Native versions of a few hot game functions.
 *
 * 1. Input: the input library's per-frame update of a key
 * (tdp_input_key.update) and of one of its bindings (tdp_input_action.update). Every frame
 * the game updates ~40 keys and ~50 bindings; compiled, each binding is a method call with
 * its own frame, the key re-reads its fields by name around every call, and the argument and
 * `undefined` reads go through the runtime: ~1.5 ms a frame on the Vita.
 *
 * These do what the compiled code (aot_gen.c's translation of the bytecode) does, step for
 * step: the same fields read and written in the same order, the same builtins called with
 * the same arguments, the same helpers for comparisons, arithmetic and truth (aot_api.h),
 * the same array write-back with its copy-on-write owner. Only the overhead goes: a
 * binding's update is called directly instead of through its method, each field is found
 * once, the argument is a C variable.
 *
 * They are made for one game build: they turn on only when the game's bytecode hash is the
 * one they were written against and every function and field they use is found. Anything
 * unexpected at run time (a missing field, a replaced update method), found before they
 * have changed anything, hands the call back to the compiled code. PT_NATIVE=0 turns them off (A/B tests).
 */
#define AOT_GENERATED 1
#include "aot_api.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

const AotApi *vm_aot_api(void);
#include "prof.h"

/* data.win bytecode the functions below were written against (aot_code_hash) */
#define NATIVE_INPUT_CODE_HASH 0x271d5b5au

typedef bool (*NativeFn)(VM *vm, int argc, RValue *args, RValue *ret);

static struct {
	int code_key, code_act;                    /* the two update functions */
	int f_kc, f_kcp, f_kcr, f_gbc, f_gbcp, f_gbcr;   /* keyboard_check..., gamepad_button_check... */
	int v_type, v_value, v_held, v_pressed, v_released, v_axis, v_actions, v_update;
	/* analog-stick bindings */
	int f_iexists, f_vgg, f_axis;              /* instance_exists, variable_global_get, gamepad_axis_value */
	int obj_assigner;                          /* obj_inputAssigner */
	int v_pindex, v_pdevice, v_cdz, v_cdz_press, v_cdz_horiz, v_cdz_vert, v_jdir, v_stick;
	int g_dz_press, g_dz_horiz, g_dz_vert;     /* global.input_controller_deadzone_* */
	int64_t owner_key, owner_stick;            /* the setowner constants */
	bool direct_checks;                        /* the check builtins called directly (not when they are logged) */
	/* tdp_input_update, tdp_input_get */
	int code_update, code_get, f_set_dz, f_map_first, f_map_size, f_map_value, f_map_next, g_input_list, g_ctrl_dz;
	/* scr_solid */
	int code_solid;
	int f_place_meeting, f_instance_place, f_place_list, f_list_value, f_list_clear, f_check_slope;
	int obj_solid, obj_platform, obj_slope;
	int g_instancelist;
	int vidx_id;                               /* the variable entry of the builtin `id` */
	bool solid_on;
	/* scr_collide */
	int code_collide, f_scr_solid, f_other, f_floor, f_round, f_abs, f_sign;
	int obj_movingplatform;
	int id_grounded, id_platformid, id_hsp_carry, id_vsp_carry, id_vsp, id_hsp, id_grav, id_v_velocity;
	int vx_grounded, vx_platformid, vx_hsp_carry, vx_vsp_carry, vx_vsp, vx_hsp, vx_grav, vx_v_velocity;
	int vx_bbox_bottom, vx_bbox_top, vx_bbox_right, vx_bbox_left, vx_sprite_height, vx_y;
	/* scr_solid_player, check_slope_player */
	int code_solidp, code_slopep, f_slopep, f_get_parent, f_destroy;
	int obj_ghostwall, obj_mach3solid, obj_grindrail, obj_grindrailslope;
	int par_destr[5];                          /* the parents whose blocks a body slam / dive breaks */
	int id_state, vx_state, id_mach3boost, vx_mach3boost, id_taunt, vx_taunt, vx_object_index;
	bool slopep_on;
} N;

static const AotApi *A;

NativeFn *native_fns;   /* per code entry (vm.c run) */
int native_n;

static int find_func(GameData *gd, const char *name)
{
	for (int i = 0; i < gd->nfuncs; i++)
		if (gd->funcs[i].name && strcmp(gd->funcs[i].name, name) == 0)
			return i;
	return -1;
}

/* the slot id of a self (or, global = true, a global) variable; -1 if missing or ambiguous */
static int find_var_in(GameData *gd, const char *name, bool global)
{
	int id = -1;
	for (int i = 0; i < gd->nvars; i++) {
		const VarDef *v = &gd->vars[i];
		if (!v->name || strcmp(v->name, name) != 0 || v->builtin >= 0 || v->inst_type == -7 || (v->inst_type == -5) != global)
			continue;
		if (id >= 0 && id != v->var_id)
			return -1;
		id = v->var_id;
	}
	return id;
}

static int find_var(GameData *gd, const char *name) { return find_var_in(gd, name, false); }

static inline RValue *own(GMObject *o, int id) { return a_map_get(&o->vars, id); }

static inline void set_field(RValue *slot, RValue v)
{
	a_release(*slot);
	*slot = v;
}

static inline RValue call1(VM *vm, int f, RValue a)
{
	RValue argv[1] = { a };
	RValue r = A->call(vm, f, 1, argv);
	a_release(argv[0]);
	return r;
}

static inline RValue call2(VM *vm, int f, RValue a, RValue b)
{
	RValue argv[2] = { a, b };
	RValue r = A->call(vm, f, 2, argv);
	a_release(argv[0]);
	a_release(argv[1]);
	return r;
}

static inline bool eq(RValue a, RValue b)   /* a_compare(...) == 0 with ok; borrows both */
{
	bool ok;
	int c = a_compare(A, a, b, &ok);
	return ok && c == 0;
}

/* the device argument: `if (argument0 == undefined) argument0 = -1` */
static inline RValue device_arg(int argc, RValue *args)
{
	RValue d = argc > 0 ? args[0] : a_undef();
	if (eq(d, a_undef()))
		return a_int(-1);
	a_retain(d);
	return d;
}

static inline bool gt(RValue a, RValue b) { bool ok; int c = a_compare(A, a, b, &ok); return ok && c > 0; }
static inline bool lt(RValue a, RValue b) { bool ok; int c = a_compare(A, a, b, &ok); return ok && c < 0; }

/* unary minus (neg.v); the result is new, a is borrowed */
static inline RValue neg(RValue a) { return a.kind == VT_INT64 ? a_int64(-a.i64) : a_real(-a_to_real(A, a)); }

static inline bool gt_neg(RValue a, RValue b) { RValue n = neg(b); bool r = gt(a, n); a_release(n); return r; }
static inline bool lt_neg(RValue a, RValue b) { RValue n = neg(b); bool r = lt(a, n); a_release(n); return r; }

static inline RValue copy(RValue v) { a_retain(v); return v; }

/* the analog-stick binding (type 2) */
static bool stick_update(VM *vm, GMObject *b, RValue dev, RValue *value, RValue *held, RValue *pressed,
                         RValue *released, RValue *axis)
{
	RValue *jd = own(b, N.v_jdir), *sp = own(b, N.v_stick), *cdz = own(b, N.v_cdz);
	if (!jd || !sp || sp->kind != VT_ARRAY || !cdz)
		return false;
	/* _pindex: the player this stick is for */
	RValue pindex = a_int(0);
	RValue ie = call1(vm, N.f_iexists, a_int(N.obj_assigner));
	bool exists = a_to_bool(ie);
	a_release(ie);
	if (exists) {
		GMObject *t = A->scope_target(vm, N.obj_assigner);
		RValue *pi = t ? a_member(t, N.v_pindex) : NULL;
		if (!pi)
			return false;
		pindex = copy(*pi);
		t = A->scope_target(vm, N.obj_assigner);
		RValue *pd = t ? a_member(t, N.v_pdevice) : NULL;
		if (!pd || pd->kind != VT_ARRAY) {
			a_release(pindex);
			return false;
		}
		RValue dv = A->pushaf(*pd, (int32_t)a_to_int(A, pindex));
		bool differ = !eq(dev, dv);
		a_release(dv);
		if (differ) {
			bool nb = !a_to_bool(pindex);
			a_release(pindex);
			pindex = a_bool(nb);
		}
	}
	/* dead zones */
	RValue pdz, hdz, vdz = a_undef();
	if (!a_to_bool(*cdz)) {
		RValue *g1 = a_member(vm->global, N.g_dz_press), *g2 = a_member(vm->global, N.g_dz_horiz),
		       *g3 = a_member(vm->global, N.g_dz_vert);
		if (!g1 || !g2 || !g3) {
			a_release(pindex);
			return false;
		}
		pdz = copy(*g1);
		hdz = copy(*g2);
		vdz = copy(*g3);
	} else {
		RValue *n1 = a_member(b, N.v_cdz_press), *n2 = a_member(b, N.v_cdz_horiz), *n3 = a_member(b, N.v_cdz_vert);
		if (!n1 || !n2 || !n3) {
			a_release(pindex);
			return false;
		}
		pdz = call1(vm, N.f_vgg, copy(*n1));
		hdz = call1(vm, N.f_vgg, copy(*n2));
		a_release(hdz);
		hdz = call1(vm, N.f_vgg, copy(*n3));   /* (the game's: the vertical one into hdz too) */
	}
	RValue last_held = copy(*held);
	RValue dz = a_undef();
	if (eq(*value, a_int(32785)) || eq(*value, a_int(32787)))
		dz = copy(hdz);
	else if (eq(*value, a_int(32786)) || eq(*value, a_int(32788)))
		dz = copy(vdz);
	/* from here on the binding changes */
	set_field(axis, call2(vm, N.f_axis, copy(dev), copy(*value)));
	RValue pc = a_undef();   /* press_check */
	int dir = eq(*jd, a_int(0)) ? 0 : eq(*jd, a_int(1)) ? 1 : eq(*jd, a_int(-1)) ? -1 : 2;
	if (dir != 2) {
		bool p = dir == 0 ? (gt(*axis, pdz) || lt_neg(*axis, pdz)) : dir == 1 ? gt(*axis, pdz) : lt_neg(*axis, pdz);
		pc = a_bool(p);
		bool np = false;
		if (a_to_bool(pc)) {
			RValue e = A->pushaf(*own(b, N.v_stick), (int32_t)a_to_int(A, pindex));
			np = !a_to_bool(e);
			a_release(e);
		}
		set_field(pressed, a_bool(np));
		if (dir == 0) {
			set_field(held, a_bool(gt(*axis, dz) || lt_neg(*axis, dz)));
			bool r = gt_neg(*axis, dz) && lt(*axis, dz) ? a_to_bool(last_held) : false;
			set_field(released, a_bool(r));
		} else {
			set_field(held, a_bool(dir == 1 ? gt(*axis, dz) : lt_neg(*axis, dz)));
			bool r = !a_to_bool(*held) ? a_to_bool(last_held) : false;
			set_field(released, a_bool(r));
		}
	}
	/* stickpressed[_pindex] = press_check */
	vm->array_owner = N.owner_stick;
	A->slot_set_index(vm, own(b, N.v_stick), (int32_t)a_to_int(A, pindex), a_bool(a_to_bool(pc)));
	a_release(pc);
	a_release(dz);
	a_release(last_held);
	a_release(pdz);
	a_release(hdz);
	a_release(vdz);
	a_release(pindex);
	return true;
}

/* keyboard_check*(x) or gamepad_button_check*(dev, x): the builtin's result; takes x. The
 * checks only read the input state, so calling the builtins' code directly is the same. */
static inline RValue check(VM *vm, int kind, int f, RValue dev, RValue x)
{
	if (!N.direct_checks)
		return kind ? call2(vm, f, copy(dev), x) : call1(vm, f, x);
	int which = (f == N.f_kc || f == N.f_gbc) ? 0 : (f == N.f_kcp || f == N.f_gbcp) ? 1 : 2;
	bool r = kind ? input_check_rv(3 + which, dev, x) : input_check_rv(which, x, a_undef());
	a_release(x);
	return a_bool(r);
}

/* tdp_input_action.update(device), self = the binding. false: not handled (nothing
 * changed), run the compiled one. */
static bool action_update(VM *vm, GMObject *b, RValue dev)
{
	RValue *type = own(b, N.v_type), *value = own(b, N.v_value), *held = own(b, N.v_held),
	       *pressed = own(b, N.v_pressed), *released = own(b, N.v_released), *axis = own(b, N.v_axis);
	if (!type || !value || !held || !pressed || !released || !axis)
		return false;
	int kind;
	if (eq(*type, a_int64(0)))
		kind = 0;
	else if (eq(*type, a_int64(1)))
		kind = 1;
	else if (eq(*type, a_int64(2)))
		return stick_update(vm, b, dev, value, held, pressed, released, axis);
	else
		return true;    /* no case: the switch does nothing */
	int f_chk = kind ? N.f_gbc : N.f_kc, f_prs = kind ? N.f_gbcp : N.f_kcp, f_rel = kind ? N.f_gbcr : N.f_kcr;
#define CHECK(f, x) check(vm, kind, (f), dev, (x))
	if (value->kind == VT_ARRAY) {   /* is_array(value): a pair of buttons, an axis from -1 to 1 */
		RValue last_held = *held;
		a_retain(last_held);
		RValue hi = CHECK(f_chk, A->pushaf(*value, 1));
		RValue lo = CHECK(f_chk, A->pushaf(*value, 0));
		RValue d = a_arith(vm, A, 0x0d, hi, lo);
		a_release(hi);
		a_release(lo);
		set_field(axis, d);
		hi = CHECK(f_prs, A->pushaf(*value, 1));
		lo = CHECK(f_prs, A->pushaf(*value, 0));
		d = a_arith(vm, A, 0x0d, hi, lo);
		a_release(hi);
		a_release(lo);
		bool p = !eq(d, a_int(0));
		a_release(d);
		set_field(pressed, a_bool(p));
		set_field(held, a_bool(!eq(*axis, a_int(0))));
		bool r = eq(*axis, a_int(0)) ? a_to_bool(last_held) : false;
		a_release(last_held);
		set_field(released, a_bool(r));
	} else {
		RValue v = *value;
		set_field(pressed, CHECK(f_prs, (a_retain(v), v)));
		set_field(held, CHECK(f_chk, (a_retain(v), v)));
		set_field(released, CHECK(f_rel, (a_retain(v), v)));
	}
#undef CHECK
	return true;
}

static bool native_action(VM *vm, int argc, RValue *args, RValue *ret)
{
	GMObject *b = vm->self;
	if (!b)
		return false;
	RValue dev = device_arg(argc, args);
	bool ok = action_update(vm, b, dev);
	a_release(dev);
	if (ok)
		*ret = a_undef();
	return ok;
}

/* tdp_input_key.update(device), self = the key */
static bool native_key(VM *vm, int argc, RValue *args, RValue *ret)
{
	GMObject *k = vm->self;
	if (!k)
		return false;
	RValue *kp = own(k, N.v_pressed), *kh = own(k, N.v_held), *kr = own(k, N.v_released), *ka = own(k, N.v_axis),
	       *acts = own(k, N.v_actions);
	if (!kp || !kh || !kr || !ka || !acts || acts->kind != VT_ARRAY)
		return false;
	RValue dev = device_arg(argc, args);
	set_field(kp, a_bool(false));
	set_field(kh, a_bool(false));
	set_field(kr, a_bool(false));
	set_field(ka, a_int(0));
	for (int i = 0;; i++) {
		acts = own(k, N.v_actions);
		if (!(acts && acts->kind == VT_ARRAY && i < acts->a->len))
			break;
		RValue b = A->pushaf(*acts, i);
		/* b.update(device) */
		GMObject *bo = A->resolve(vm, b);
		RValue *fnp = bo ? a_member(bo, N.v_update) : NULL;
		bool done = false;
		if (bo && fnp && fnp->kind == VT_OBJECT && fnp->o && fnp->o->type == OBJ_METHOD) {
			Method *m = (Method *)fnp->o;
			if (!m->is_builtin && m->func == N.code_act && m->self.kind == VT_UNDEFINED) {
				GMObject *os = vm->self, *oo = vm->other;
				vm->self = bo;
				vm->other = os;
				if (g_prof_on)
					prof_enter(N.code_act);
				done = action_update(vm, bo, dev);
				if (g_prof_on)
					prof_leave();
				vm->self = os;
				vm->other = oo;
			}
		}
		if (!done) {
			RValue fn = bo && fnp ? *fnp : a_undef();
			a_retain(fn);
			RValue argv[1] = { dev };
			a_retain(dev);
			a_retain(b);
			RValue r = A->callv(vm, fn, b, 1, argv);
			a_release(argv[0]);
			a_release(fn);
			a_release(b);
			a_release(r);
		}
		bo = A->resolve(vm, b);
		RValue *p;
		p = bo ? a_member(bo, N.v_pressed) : NULL;
		if (p && a_to_bool(*p))
			set_field(own(k, N.v_pressed), a_bool(true));
		p = bo ? a_member(bo, N.v_held) : NULL;
		if (p && a_to_bool(*p))
			set_field(own(k, N.v_held), a_bool(true));
		p = bo ? a_member(bo, N.v_released) : NULL;
		if (p && a_to_bool(*p))
			set_field(own(k, N.v_released), a_bool(true));
		/* actions[i] = b, after setowner */
		vm->array_owner = N.owner_key;
		A->slot_set_index(vm, own(k, N.v_actions), i, b);   /* takes b */
	}
	a_release(dev);
	*ret = a_undef();
	return true;
}

/* tdp_input_update(device): every key's update(device), in the order of global.input_list,
 * as the compiled code (the same map calls); a key whose update is tdp_input_key.update is
 * updated by native_key directly instead of through the method call. */
static bool native_update(VM *vm, int argc, RValue *args, RValue *ret)
{
	RValue *gl = a_member(vm->global, N.g_input_list), *gdz = a_member(vm->global, N.g_ctrl_dz);
	if (!gl || !gdz)
		return false;
	RValue dev = device_arg(argc, args);
	RValue r = call2(vm, N.f_set_dz, copy(dev), copy(*gdz));
	a_release(r);
	gl = a_member(vm->global, N.g_input_list);
	RValue key = call1(vm, N.f_map_first, gl ? copy(*gl) : a_undef());
	gl = a_member(vm->global, N.g_input_list);
	RValue num = call1(vm, N.f_map_size, gl ? copy(*gl) : a_undef());
	for (int i = 0; lt(a_real(i), num); i++) {
		gl = a_member(vm->global, N.g_input_list);
		RValue k = call2(vm, N.f_map_value, gl ? copy(*gl) : a_undef(), copy(key));
		GMObject *ko = A->resolve(vm, k);
		RValue *fnp = ko ? a_member(ko, N.v_update) : NULL;
		bool done = false;
		if (ko && fnp && fnp->kind == VT_OBJECT && fnp->o && fnp->o->type == OBJ_METHOD) {
			Method *m = (Method *)fnp->o;
			if (!m->is_builtin && m->func == N.code_key && m->self.kind == VT_UNDEFINED) {
				GMObject *os = vm->self, *oo = vm->other;
				vm->self = ko;
				vm->other = os;
				if (g_prof_on)
					prof_enter(N.code_key);
				RValue argv[1] = { dev }, kr;
				done = native_key(vm, 1, argv, &kr);
				if (done)
					a_release(kr);
				if (g_prof_on)
					prof_leave();
				vm->self = os;
				vm->other = oo;
			}
		}
		if (!done) {
			RValue fn = ko && fnp ? *fnp : a_undef();
			a_retain(fn);
			RValue argv[1] = { dev };
			a_retain(dev);
			RValue cr = A->callv(vm, fn, k, 1, argv);
			a_release(argv[0]);
			a_release(fn);
			a_release(cr);
		}
		a_release(k);
		gl = a_member(vm->global, N.g_input_list);
		key = call2(vm, N.f_map_next, gl ? copy(*gl) : a_undef(), key);
	}
	a_release(num);
	a_release(key);
	a_release(dev);
	*ret = a_undef();
	return true;
}

/* tdp_input_get(name): ds_map_find_value(global.input_list, name) */
static bool native_get(VM *vm, int argc, RValue *args, RValue *ret)
{
	RValue *gl = a_member(vm->global, N.g_input_list);
	if (!gl)
		return false;
	*ret = call2(vm, N.f_map_value, copy(*gl), argc > 0 ? copy(args[0]) : a_undef());
	return true;
}

/* 2. scr_solid(x, y): is there a wall (solid, a platform being landed on from above, or a
 * slope) at x, y? The game moves the instance there, asks, and moves it back. Here the
 * questions get the position as arguments (as the game's own calls already pass it) and the
 * instance is only moved when the slope check has to run the game's check_slope, which reads
 * it: when there is a slope under it. Not moving it changes nothing the game can see: x and y
 * end as they were, and the collision grid's queue only notes moves (the drain reads the
 * current values). Results and calls are otherwise those of the compiled code. */
static inline bool num_arg(RValue v)
{
	return v.kind == VT_REAL || v.kind == VT_INT32 || v.kind == VT_INT64 || v.kind == VT_BOOL;
}

static inline void inst_set_xy(Instance *in, double x, double y)   /* the compiled code's x / y write */
{
	in->x = x;
	if (!in->geo_queued)
		A->geo_moved(in);
	in->y = y;
	if (!in->geo_queued)
		A->geo_moved(in);
}

static inline bool place_meeting3(VM *vm, double x, double y, RValue obj)   /* takes obj */
{
	RValue argv[3] = { a_real(x), a_real(y), obj };
	RValue r = A->call(vm, N.f_place_meeting, 3, argv);
	a_release(argv[2]);
	bool b = a_to_bool(r);
	a_release(r);
	return b;
}

static bool native_solid(VM *vm, int argc, RValue *args, RValue *ret)
{
	GMObject *self = vm->self;
	if (!A_INST(self) || argc < 2 || !num_arg(args[0]) || !num_arg(args[1]))
		return false;
	Instance *in = (Instance *)self;
	double old_x = in->x, old_y = in->y;
	double x = a_to_real(A, args[0]), y = a_to_real(A, args[1]);
	if (place_meeting3(vm, x, y, a_int(N.obj_solid))) {
		*ret = a_bool(true);
		return true;
	}
	/* a platform, when moving down onto it: one the instance was not already inside */
	if (gt(a_real(y), a_real(old_y)) && place_meeting3(vm, x, y, a_int(N.obj_platform))) {
		RValue *lp = a_member(vm->global, N.g_instancelist);
		if (!lp)
			return false;   /* (nothing changed yet) */
		RValue list = copy(*lp);
		RValue argv[5] = { a_real(x), a_real(y), a_int(N.obj_platform), list, a_bool(false) };
		RValue num = A->call(vm, N.f_place_list, 5, argv);
		a_release(argv[3]);
		bool collided = false;
		for (int i = 0;; i++) {
			if (!lt(a_int(i), num))
				break;
			lp = a_member(vm->global, N.g_instancelist);
			RValue l2 = lp ? copy(*lp) : a_undef();
			RValue b = call2(vm, N.f_list_value, l2, a_int(i));
			GMObject *bt = A->resolve(vm, b);
			RValue bid = A_INST(bt) ? a_real(((Instance *)bt)->id) : A->var_get(vm, N.vidx_id, bt, 0, -1);
			bool differ = !eq(a_real(in->id), bid);
			a_release(bid);
			bool hit = false;
			if (differ && !place_meeting3(vm, x, old_y, copy(b)))
				hit = place_meeting3(vm, x, y, copy(b));
			a_release(b);
			if (hit)
				collided = true;
		}
		a_release(num);
		lp = a_member(vm->global, N.g_instancelist);
		RValue r = call1(vm, N.f_list_clear, lp ? copy(*lp) : a_undef());
		a_release(r);
		if (collided) {
			*ret = a_bool(true);
			return true;
		}
	}
	/* check_slope(obj_slope): its first step, instance_place, decides whether it does more */
	RValue argv[3] = { a_real(x), a_real(y), a_int(N.obj_slope) };
	RValue s = A->call(vm, N.f_instance_place, 3, argv);
	bool any = a_to_bool(s);
	a_release(s);
	bool slope = false;
	if (any) {
		inst_set_xy(in, x, y);
		RValue r = call1(vm, N.f_check_slope, a_int(N.obj_slope));
		slope = a_to_bool(r);
		a_release(r);
		inst_set_xy(in, old_x, old_y);
	}
	*ret = a_bool(slope);
	return true;
}

/* 3. scr_collide(): an enemy's (and most other moving objects') move: vertical then
 * horizontal steps of one bounding box at a time, then a pixel at a time, against
 * scr_solid; slopes; riding moving platforms; the grounded flag. As the compiled code, step
 * for step (the same reads, writes, calls and comparisons, in the same order), with two
 * differences that change nothing the game can see: scr_solid is called directly (the
 * native above; through the runtime when that is off), and the locals, which are numbers
 * whenever the speeds are, are C doubles. The speeds (and a riding platform's) are checked
 * to be plain numbers before anything is changed; otherwise the compiled code runs. */
static inline int dcmp(double x, double y)   /* a_compare for two reals */
{
	if (a_fabs(x - y) <= GM_EPSILON_)
		return 0;
	return x < y ? -1 : 1;
}

static inline bool plain_num(RValue *p) { return p && (p->kind == VT_REAL || p->kind == VT_INT32); }

static inline RValue sget(VM *vm, GMObject *o, int id, int vx, int inst)   /* a member read, new value */
{
	RValue *p = a_member(o, id);
	if (p) {
		a_retain(*p);
		return *p;
	}
	return A->var_get(vm, vx, o, inst, -1);
}

static inline void sset(VM *vm, GMObject *o, int id, int vx, RValue v)   /* a self write; takes v */
{
	RValue *p = o ? a_map_get(&o->vars, id) : NULL;
	if (p) {
		a_release(*p);
		*p = v;
	} else {
		A->var_set(vm, vx, o, -1, -1, v);
	}
}

static inline void set_x(Instance *in, double x) { in->x = x; if (!in->geo_queued) A->geo_moved(in); }
static inline void set_y(Instance *in, double y) { in->y = y; if (!in->geo_queued) A->geo_moved(in); }

static bool solid_q(VM *vm, double x, double y)
{
	RValue r;
	RValue argv[2] = { a_real(x), a_real(y) };
	if (!N.solid_on || !native_solid(vm, 2, argv, &r))
		r = A->call(vm, N.f_scr_solid, 2, argv);
	bool b = a_to_bool(r);
	a_release(r);
	return b;
}

static inline double num_of(RValue r)   /* a number result (a_arith of two plain numbers); takes r */
{
	double d = r.kind == VT_REAL ? r.r : a_to_real(A, r);
	a_release(r);
	return d;
}

static inline double bi1(VM *vm, RValue (*fn)(VM *, const AotApi *, uint32_t, RValue *), int f, double d)
{
	RValue argv[1] = { a_real(d) };
	return num_of(fn(vm, A, (uint32_t)f, argv));
}

static inline double bbox_size(VM *vm, GMObject *self, int vhi, int vlo)
{
	RValue a = A->var_get(vm, vhi, self, -1, -1), b = A->var_get(vm, vlo, self, -1, -1);
	RValue r = a_arith(vm, A, 0x0d, a, b);
	a_release(a);
	a_release(b);
	return num_of(r);
}

static inline bool place3(VM *vm, double x, double y, RValue obj)   /* place_meeting; takes obj */
{
	RValue argv[3] = { a_real(x), a_real(y), obj };
	RValue r = A->call(vm, N.f_place_meeting, 3, argv);
	a_release(argv[2]);
	bool b = a_to_bool(r);
	a_release(r);
	return b;
}

static inline RValue ref_get(VM *vm, RValue ref, int id, int vx)   /* ref.var; borrows ref */
{
	GMObject *t = A->resolve(vm, ref);
	return sget(vm, t, id, vx, 0);
}

static inline RValue abs_rv(VM *vm, RValue v)   /* abs(v); takes v */
{
	RValue argv[1] = { v };
	RValue r = a_bi_abs(vm, A, (uint32_t)N.f_abs, argv);
	a_release(argv[0]);
	return r;
}

static inline double abs_of(VM *vm, RValue v) { return num_of(abs_rv(vm, v)); }

static bool native_collide(VM *vm, int argc, RValue *args, RValue *ret)
{
	(void)argc; (void)args;
	GMObject *self = vm->self;
	if (!A_INST(self))
		return false;
	Instance *in = (Instance *)self;
	if (!plain_num(a_member(self, N.id_vsp)) || !plain_num(a_member(self, N.id_vsp_carry))
	    || !plain_num(a_member(self, N.id_hsp)) || !plain_num(a_member(self, N.id_hsp_carry)))
		return false;
	/* with (instance_place(x, y + 2, obj_movingplatform)) with (other) ...: a query, made first
	 * so that the platform's speeds can be checked too */
	RValue plat;
	{
		RValue argv[3] = { a_real(in->x), a_real(in->y + 2), a_int(N.obj_movingplatform) };
		plat = A->call(vm, N.f_instance_place, 3, argv);
	}
	GMObject *pt = A->resolve(vm, plat);
	if (A_INST(pt) && (!plain_num(a_member(pt, N.id_hsp)) || !plain_num(a_member(pt, N.id_vsp)))) {
		a_release(plat);
		return false;
	}
	sset(vm, self, N.id_grounded, N.vx_grounded, a_bool(false));
	{
		AotEnv e0, e1;
		if (A->env_enter(vm, &e0, plat)) {
			do {
				RValue o = A->call(vm, N.f_other, 0, NULL);
				bool in1 = A->env_enter(vm, &e1, o);
				a_release(o);
				if (in1) {
					do {
						RValue o2 = A->call(vm, N.f_other, 0, NULL);
						GMObject *me = vm->self, *ot = vm->other;
						double vv = abs_of(vm, sget(vm, ot, N.id_v_velocity, N.vx_v_velocity, -2));
						RValue sy = A_INST(me) ? a_real(((Instance *)me)->y) : A->var_get(vm, N.vx_y, me, -1, -1);
						double yy = num_of(a_arith(vm, A, 0x0d, sy, a_real(3 + vv)));
						a_release(sy);
						double xx = A_INST(me) ? ((Instance *)me)->x : 0;
						if (!place3(vm, xx, yy, o2)) {
							sset(vm, me, N.id_platformid, N.vx_platformid, A_INST(ot) ? a_real(((Instance *)ot)->id) : A->var_get(vm, N.vidx_id, ot, -2, -1));
							sset(vm, me, N.id_hsp_carry, N.vx_hsp_carry, sget(vm, ot, N.id_hsp, N.vx_hsp, -2));
							RValue av;
							{
								RValue argv[1] = { sget(vm, ot, N.id_vsp, N.vx_vsp, -2) };
								av = a_bi_abs(vm, A, (uint32_t)N.f_abs, argv);
								a_release(argv[0]);
							}
							bool fast = gt(av, a_int(2));
							a_release(av);
							if (fast)
								sset(vm, me, N.id_vsp_carry, N.vx_vsp_carry, sget(vm, ot, N.id_vsp, N.vx_vsp, -2));
						}
					} while (A->env_next(vm, &e1));
				}
			} while (A->env_next(vm, &e0));
		}
	}
	a_release(plat);
	/* vertical */
	double vf, ty, bsy, t, sv;
	{
		RValue a = sget(vm, self, N.id_vsp, N.vx_vsp, -1), b = sget(vm, self, N.id_vsp_carry, N.vx_vsp_carry, -1);
		vf = num_of(a_arith(vm, A, 0x0c, a, b));
		a_release(a);
		a_release(b);
	}
	sset(vm, self, N.id_vsp_carry, N.vx_vsp_carry, a_int(0));
	ty = bi1(vm, a_bi_round, N.f_round, in->y + vf);
	bsy = bbox_size(vm, self, N.vx_bbox_bottom, N.vx_bbox_top);
	t = bi1(vm, a_bi_abs, N.f_abs, ty - in->y) / bsy;
	sv = bi1(vm, a_bi_sign, N.f_sign, vf);
	for (double i = 0; dcmp(i, t) < 0; i = i + 1) {
		if (!solid_q(vm, in->x, in->y + bsy * sv)) {
			set_y(in, in->y + bsy * sv);
			if ((dcmp(vf, 0) > 0 && dcmp(in->y, ty) >= 0) || (dcmp(vf, 0) < 0 && dcmp(in->y, ty) <= 0)) {
				set_y(in, ty);
				break;
			}
			continue;
		}
		for (int32_t n = (int32_t)a_to_int(A, a_real(bi1(vm, a_bi_abs, N.f_abs, ty - in->y))); n > 0; n--) {
			if (!solid_q(vm, in->x, in->y + sv)) {
				set_y(in, in->y + sv);
			} else {
				sset(vm, self, N.id_vsp, N.vx_vsp, a_int(0));
				break;
			}
		}
		break;
	}
	/* horizontal */
	double hf, tx, bsx, sh;
	{
		RValue a = sget(vm, self, N.id_hsp, N.vx_hsp, -1), b = sget(vm, self, N.id_hsp_carry, N.vx_hsp_carry, -1);
		hf = num_of(a_arith(vm, A, 0x0c, a, b));
		a_release(a);
		a_release(b);
	}
	sset(vm, self, N.id_hsp_carry, N.vx_hsp_carry, a_int(0));
	tx = bi1(vm, a_bi_round, N.f_round, in->x + hf);
	bsx = bbox_size(vm, self, N.vx_bbox_right, N.vx_bbox_left);
	t = bi1(vm, a_bi_abs, N.f_abs, tx - in->x) / bsx;
	sh = bi1(vm, a_bi_sign, N.f_sign, hf);
	bool down = solid_q(vm, in->x, in->y + 1);
	for (double i = 0; dcmp(i, t) < 0; i = i + 1) {
		if (!solid_q(vm, in->x + bsx * sh, in->y) && down == solid_q(vm, in->x + bsx * sh, in->y + 1)) {
			set_x(in, in->x + bsx * sh);
			if ((dcmp(hf, 0) > 0 && dcmp(in->x, tx) >= 0) || (dcmp(hf, 0) < 0 && dcmp(in->x, tx) <= 0)) {
				set_x(in, tx);
				break;
			}
			continue;
		}
		for (int32_t n = (int32_t)a_to_int(A, a_real(bi1(vm, a_bi_abs, N.f_abs, tx - in->x))); n > 0; n--) {
			for (double k = 1; dcmp(k, 3) <= 0; k = k + 1) {
				if (solid_q(vm, in->x + sh, in->y) && !solid_q(vm, in->x + sh, in->y - k))
					set_y(in, in->y - k);
				if (!solid_q(vm, in->x + sh, in->y) && !solid_q(vm, in->x + sh, in->y + 1)
				    && solid_q(vm, in->x + sh, in->y + (k + 1)))
					set_y(in, in->y + k);
			}
			if (!solid_q(vm, in->x + sh, in->y)) {
				set_x(in, in->x + sh);
			} else {
				sset(vm, self, N.id_hsp, N.vx_hsp, a_int(0));
				break;
			}
		}
	}
	/* gravity */
	{
		RValue v = sget(vm, self, N.id_vsp, N.vx_vsp, -1);
		bool below = lt(v, a_int(10));
		a_release(v);
		if (below) {
			RValue a = sget(vm, self, N.id_vsp, N.vx_vsp, -1), b = sget(vm, self, N.id_grav, N.vx_grav, -1);
			RValue r = a_arith(vm, A, 0x0c, a, b);
			a_release(a);
			a_release(b);
			sset(vm, self, N.id_vsp, N.vx_vsp, r);
		}
	}
	/* riding a platform */
	RValue pid = sget(vm, self, N.id_platformid, N.vx_platformid, -1);
	bool riding = !eq(pid, a_int(-4));
	a_release(pid);
	if (riding) {
		bool off;
		RValue v = sget(vm, self, N.id_vsp, N.vx_vsp, -1);
		off = lt(v, a_int(0));
		a_release(v);
		if (!off) {
			RValue r = call1(vm, N.f_iexists, sget(vm, self, N.id_platformid, N.vx_platformid, -1));
			off = !a_to_bool(r);
			a_release(r);
		}
		if (!off) {
			RValue p1 = sget(vm, self, N.id_platformid, N.vx_platformid, -1);
			RValue p2 = sget(vm, self, N.id_platformid, N.vx_platformid, -1);
			double vv = abs_of(vm, ref_get(vm, p2, N.id_v_velocity, N.vx_v_velocity));
			a_release(p2);
			off = !place3(vm, in->x, (in->y + 12) + vv * 2, p1);
		}
		if (off) {
			sset(vm, self, N.id_platformid, N.vx_platformid, a_int(-4));
			set_y(in, bi1(vm, a_bi_floor, N.f_floor, in->y));
		} else {
			sset(vm, self, N.id_grounded, N.vx_grounded, a_bool(true));
			sset(vm, self, N.id_vsp, N.vx_vsp, sget(vm, self, N.id_grav, N.vx_grav, -1));
			RValue p = sget(vm, self, N.id_platformid, N.vx_platformid, -1);
			RValue pv = ref_get(vm, p, N.id_vsp, N.vx_vsp);
			a_release(p);
			bool up = gt(pv, a_int(0));
			a_release(pv);
			if (up) {
				p = sget(vm, self, N.id_platformid, N.vx_platformid, -1);
				RValue av = abs_rv(vm, ref_get(vm, p, N.id_v_velocity, N.vx_v_velocity));
				a_release(p);
				sset(vm, self, N.id_vsp, N.vx_vsp, av);
			}
			p = sget(vm, self, N.id_platformid, N.vx_platformid, -1);
			{
				GMObject *t2 = A->resolve(vm, p);
				RValue py = A_INST(t2) ? a_real(((Instance *)t2)->y) : A->var_get(vm, N.vx_y, t2, 0, -1);
				a_release(p);
				RValue r = a_arith(vm, A, 0x0d, py, a_int(46));
				a_release(py);
				set_y(in, a_to_real(A, r));
				a_release(r);
			}
			if (!place3(vm, in->x, in->y + 1, sget(vm, self, N.id_platformid, N.vx_platformid, -1))) {
				int32_t i = 0;
				while (!place3(vm, in->x, in->y + 1, sget(vm, self, N.id_platformid, N.vx_platformid, -1))) {
					set_y(in, in->y + 1);
					RValue sh2 = A->var_get(vm, N.vx_sprite_height, self, -1, -1);
					double ah = abs_of(vm, sh2);
					if (dcmp((double)i, ah) > 0)
						break;
				}
			}
			p = sget(vm, self, N.id_platformid, N.vx_platformid, -1);
			RValue pvv = ref_get(vm, p, N.id_v_velocity, N.vx_v_velocity);
			a_release(p);
			bool moving = !eq(pvv, a_int(0));
			a_release(pvv);
			if (moving) {
				if (solid_q(vm, in->x, in->y)) {
					for (double i = 0; solid_q(vm, in->x, in->y); i = i + 1) {
						set_y(in, in->y - 1);
						if (dcmp(i, 32) > 0)
							break;
					}
				}
				if (solid_q(vm, in->x, in->y)) {
					for (double i = 0; solid_q(vm, in->x, in->y); i = i + 1) {
						set_y(in, in->y + 1);
						if (dcmp(i, 64) > 0)
							break;
					}
				}
			}
		}
	}
	/* grounded */
	{
		RValue g = sget(vm, self, N.id_grounded, N.vx_grounded, -1);
		RValue r = a_arith(vm, A, 0x0f, g, a_int64(solid_q(vm, in->x, in->y + 1) ? 1 : 0));
		a_release(g);
		sset(vm, self, N.id_grounded, N.vx_grounded, r);
		g = sget(vm, self, N.id_grounded, N.vx_grounded, -1);
		bool b = !place3(vm, in->x, in->y, a_int(N.obj_platform)) && place3(vm, in->x, in->y + 1, a_int(N.obj_platform));
		r = a_arith(vm, A, 0x0f, g, a_int64(b ? 1 : 0));
		a_release(g);
		sset(vm, self, N.id_grounded, N.vx_grounded, r);
		RValue p = sget(vm, self, N.id_platformid, N.vx_platformid, -1);
		bool set = !eq(p, a_int(-4));
		a_release(p);
		if (!set)
			set = place3(vm, in->x, in->y + 1, a_int(N.obj_movingplatform)) && !place3(vm, in->x, in->y - 2, a_int(N.obj_movingplatform));
		if (set)
			sset(vm, self, N.id_grounded, N.vx_grounded, a_bool(true));
	}
	*ret = a_undef();
	return true;
}

/* 4. check_slope_player(obj) and scr_solid_player(x, y): the player's versions of check_slope
 * and scr_solid. As the compiled code, with the scr_solid native's difference: the player is
 * not moved to (x, y) for the queries, which take the position as arguments. It is moved,
 * as the compiled code moves it, only before something that runs game code (a block's
 * destroy event, or check_slope_player through the runtime when its native is off), and
 * from then on everything reads its real position, as the compiled code does. Where a slope
 * is found, its test reads the player's bounding box at (x, y): the instance's x / y are set
 * for that read and put back, with no query in between (the box cache follows x / y). */
void inst_bbox(VM *vm, Instance *in, double *l, double *t, double *r, double *b);

static inline void bbox4(VM *vm, Instance *in, double *l, double *t, double *r, double *b)   /* bbox_* */
{
	double l0, t0, r0, b0;
	inst_bbox(vm, in, &l0, &t0, &r0, &b0);
	*l = floor(l0);
	*t = floor(t0);
	*r = ceil(r0) - 1;
	*b = ceil(b0) - 1;
}

/* check_slope_player's body for the player at (x, y); obj is borrowed */
static bool slope_hit(VM *vm, Instance *in, double x, double y, RValue obj)
{
	a_retain(obj);
	RValue argv[3] = { a_real(x), a_real(y), obj };
	RValue s = A->call(vm, N.f_instance_place, 3, argv);
	a_release(argv[2]);
	bool any = a_to_bool(s);
	GMObject *so = any ? A->resolve(vm, s) : NULL;
	a_release(s);
	if (!any || !A_INST(so))
		return false;
	Instance *sl = (Instance *)so;
	/* the player's box (other.bbox_*) at (x, y) */
	double ox = in->x, oy = in->y, pl, pt, pr, pb;
	in->x = x;
	in->y = y;
	bbox4(vm, in, &pl, &pt, &pr, &pb);
	in->x = ox;
	in->y = oy;
	double l, t, r, b, side, start;
	bbox4(vm, sl, &l, &t, &r, &b);
	if (dcmp(sl->image_xscale, 0) > 0) {
		side = pr;
		start = b;
	} else {
		side = pl;
		start = t;
	}
	double sg = bi1(vm, a_bi_sign, N.f_sign, sl->image_xscale);
	double m = sg * (b - t) / (r - l);
	double slope = start - bi1(vm, a_bi_round, N.f_round, m * (side - l));
	return dcmp(pb, slope) >= 0;
}

static bool native_slopep(VM *vm, int argc, RValue *args, RValue *ret)
{
	GMObject *self = vm->self;
	if (!A_INST(self) || argc < 1)
		return false;
	Instance *in = (Instance *)self;
	*ret = a_bool(slope_hit(vm, in, in->x, in->y, args[0]));
	return true;
}

static inline bool self_is(VM *vm, GMObject *o, int id, int vx, int64_t v)   /* self.var == v */
{
	RValue r = sget(vm, o, id, vx, -1);
	bool b = eq(r, a_int64(v));
	a_release(r);
	return b;
}

static inline bool any_eq(RValue v, const int *set, int n)
{
	for (int i = 0; i < n; i++)
		if (eq(v, a_int(set[i])))
			return true;
	return false;
}

static inline RValue list_rv(VM *vm)   /* global.instancelist, new value */
{
	RValue *lp = a_member(vm->global, N.g_instancelist);
	return lp ? copy(*lp) : a_undef();
}

static inline RValue place_list(VM *vm, double x, double y, int obj)   /* the count */
{
	RValue argv[5] = { a_real(x), a_real(y), a_int(obj), list_rv(vm), a_bool(false) };
	RValue n = A->call(vm, N.f_place_list, 5, argv);
	a_release(argv[3]);
	return n;
}

static inline void list_clear(VM *vm)
{
	RValue r = call1(vm, N.f_list_clear, list_rv(vm));
	a_release(r);
}

static bool native_solidp(VM *vm, int argc, RValue *args, RValue *ret)
{
	GMObject *self = vm->self;
	if (!A_INST(self) || argc < 2 || !num_arg(args[0]) || !num_arg(args[1]) || !a_member(vm->global, N.g_instancelist))
		return false;
	Instance *in = (Instance *)self;
	double old_x = in->x, old_y = in->y;
	double x = a_to_real(A, args[0]), y = a_to_real(A, args[1]);
	bool moved = false;   /* is the player at (x, y), as in the compiled code? */
#define CX (moved ? in->x : x)
#define CY (moved ? in->y : y)
#define MOVE() do { if (!moved) { inst_set_xy(in, x, y); moved = true; } } while (0)
#define RETURN(v) do { if (moved) inst_set_xy(in, old_x, old_y); *ret = a_bool(v); return true; } while (0)
	/* the solids at (x, y): none when place_meeting finds none (the same test) */
	list_clear(vm);
	bool collided = false;
	if (place3(vm, CX, CY, a_int(N.obj_solid))) {
		RValue num = place_list(vm, CX, CY, N.obj_solid);
		for (int i = 0; lt(a_real(i), num); i++) {
			RValue b = call2(vm, N.f_list_value, list_rv(vm), a_real(i));
			RValue ex = call1(vm, N.f_iexists, copy(b));
			bool exists = a_to_bool(ex);
			a_release(ex);
			if (exists) {
				GMObject *bo = A->resolve(vm, b);
				RValue oi = A_INST(bo) ? a_real(((Instance *)bo)->object_index) : A->var_get(vm, N.vx_object_index, bo, 0, -1);
				if (eq(oi, a_int(N.obj_ghostwall))) {
					if (!self_is(vm, self, N.id_state, N.vx_state, 16))
						collided = true;
				} else if (eq(oi, a_int(N.obj_mach3solid))) {
					bool c = !self_is(vm, self, N.id_state, N.vx_state, 121);
					if (c && self_is(vm, self, N.id_state, N.vx_state, 105)) {
						RValue sb = sget(vm, self, N.id_mach3boost, N.vx_mach3boost, -1);
						c = !eq(a_real(in->sprite_index), sb);
						a_release(sb);
					}
					if (c && self_is(vm, self, N.id_state, N.vx_state, 61))
						c = !self_is(vm, self, N.id_taunt, N.vx_taunt, 121);
					if (c)
						collided = true;
				} else {
					collided = true;
				}
				a_release(oi);
				bo = A->resolve(vm, b);
				RValue oi2 = A_INST(bo) ? a_real(((Instance *)bo)->object_index) : A->var_get(vm, N.vx_object_index, bo, 0, -1);
				RValue par = call1(vm, N.f_get_parent, oi2);
				bool slam = self_is(vm, self, N.id_state, N.vx_state, 108) || self_is(vm, self, N.id_state, N.vx_state, 198) ||
				            self_is(vm, self, N.id_state, N.vx_state, 197);
				if (slam) {
					RValue v = sget(vm, self, N.id_vsp, N.vx_vsp, -1);
					bool ok;
					int c = a_compare(A, v, a_int(0), &ok);
					slam = ok && c >= 0;
					a_release(v);
				}
				if (slam && any_eq(par, N.par_destr, 5)) {
					collided = false;
					MOVE();   /* the destroy event runs: the player where the compiled code has it */
					RValue r = call1(vm, N.f_destroy, copy(b));
					a_release(r);
				}
				a_release(par);
			}
			a_release(b);
			if (collided)
				break;
		}
		a_release(num);
		list_clear(vm);
	}
	if (collided)
		RETURN(true);
	/* platforms, moving down onto one the player was not already in */
	if (dcmp(CY, old_y) > 0 && !self_is(vm, self, N.id_state, N.vx_state, 93) && place3(vm, CX, CY, a_int(N.obj_platform))) {
		list_clear(vm);
		RValue num = place_list(vm, CX, CY, N.obj_platform);
		collided = false;
		for (int i = 0; lt(a_real(i), num); i++) {
			RValue b = call2(vm, N.f_list_value, list_rv(vm), a_real(i));
			if (!place3(vm, CX, old_y, copy(b)) && place3(vm, CX, CY, copy(b)))
				collided = true;
			a_release(b);
		}
		a_release(num);
		list_clear(vm);
		if (collided)
			RETURN(true);
	}
	/* grind rails, likewise */
	if (dcmp(CY, old_y) > 0 && self_is(vm, self, N.id_state, N.vx_state, 78) && !place3(vm, CX, old_y, a_int(N.obj_grindrail)) &&
	    place3(vm, CX, CY, a_int(N.obj_grindrail)))
		RETURN(true);
	/* slopes */
	for (int k = 0; k < 2; k++) {
		if (k == 1 && !self_is(vm, self, N.id_state, N.vx_state, 78))
			break;
		RValue obj = a_int(k == 0 ? N.obj_slope : N.obj_grindrailslope);
		bool hit;
		if (N.slopep_on) {
			hit = slope_hit(vm, in, CX, CY, obj);
		} else {
			MOVE();
			RValue r = call1(vm, N.f_slopep, obj);
			hit = a_to_bool(r);
			a_release(r);
		}
		if (hit)
			RETURN(true);
	}
	RETURN(false);
#undef CX
#undef CY
#undef MOVE
#undef RETURN
}

static int find_builtin_var(GameData *gd, const char *name)
{
	for (int i = 0; i < gd->nvars; i++)
		if (gd->vars[i].name && strcmp(gd->vars[i].name, name) == 0 && gd->vars[i].builtin >= 0)
			return i;
	return -1;
}

static void solid_init(VM *vm)
{
	GameData *gd = vm->data;
	N.code_solid = data_find_code(gd, "gml_Script_scr_solid");
	N.f_place_meeting = find_func(gd, "place_meeting");
	N.f_instance_place = find_func(gd, "instance_place");
	N.f_place_list = find_func(gd, "instance_place_list");
	N.f_list_value = find_func(gd, "ds_list_find_value");
	N.f_list_clear = find_func(gd, "ds_list_clear");
	N.f_check_slope = find_func(gd, "gml_Script_check_slope");
	N.obj_solid = data_find_object(gd, "obj_solid");
	N.obj_platform = data_find_object(gd, "obj_platform");
	N.obj_slope = data_find_object(gd, "obj_slope");
	N.g_instancelist = find_var_in(gd, "instancelist", true);
	N.vidx_id = find_builtin_var(gd, "id");
	int need[] = { N.code_solid, N.f_place_meeting, N.f_instance_place, N.f_place_list, N.f_list_value, N.f_list_clear,
	               N.f_check_slope, N.obj_solid, N.obj_platform, N.obj_slope, N.g_instancelist, N.vidx_id };
	for (size_t i = 0; i < sizeof need / sizeof need[0]; i++)
		if (need[i] < 0) {
			vm_log("[native] scr_solid: off (item %d not found)", (int)i);
			return;
		}
	if (!getenv("PT_NATIVE_SOLID") || atoi(getenv("PT_NATIVE_SOLID")) != 0) {
		native_fns[N.code_solid] = native_solid;
		N.solid_on = true;
		vm_log("[native] scr_solid: on");
	}
}

/* the entry index of a self variable (for the runtime's var_get / var_set) */
static int find_var_entry(GameData *gd, const char *name)
{
	for (int i = 0; i < gd->nvars; i++) {
		const VarDef *v = &gd->vars[i];
		if (v->name && strcmp(v->name, name) == 0 && v->builtin < 0 && v->inst_type != -7 && v->inst_type != -5)
			return i;
	}
	return -1;
}

static void collide_init(VM *vm)
{
	GameData *gd = vm->data;
	N.code_collide = data_find_code(gd, "gml_Script_scr_collide");
	N.f_scr_solid = find_func(gd, "gml_Script_scr_solid");
	N.f_other = find_func(gd, "@@Other@@");
	N.f_iexists = find_func(gd, "instance_exists");
	N.f_floor = find_func(gd, "floor");
	N.f_round = find_func(gd, "round");
	N.f_abs = find_func(gd, "abs");
	N.f_sign = find_func(gd, "sign");
	N.obj_movingplatform = data_find_object(gd, "obj_movingplatform");
	static const char *names[] = { "grounded", "platformid", "hsp_carry", "vsp_carry", "vsp", "hsp", "grav", "v_velocity" };
	int *ids[] = { &N.id_grounded, &N.id_platformid, &N.id_hsp_carry, &N.id_vsp_carry, &N.id_vsp, &N.id_hsp, &N.id_grav, &N.id_v_velocity };
	int *vxs[] = { &N.vx_grounded, &N.vx_platformid, &N.vx_hsp_carry, &N.vx_vsp_carry, &N.vx_vsp, &N.vx_hsp, &N.vx_grav, &N.vx_v_velocity };
	for (int i = 0; i < 8; i++) {
		*ids[i] = find_var(gd, names[i]);
		*vxs[i] = find_var_entry(gd, names[i]);
	}
	N.vx_bbox_bottom = find_builtin_var(gd, "bbox_bottom");
	N.vx_bbox_top = find_builtin_var(gd, "bbox_top");
	N.vx_bbox_right = find_builtin_var(gd, "bbox_right");
	N.vx_bbox_left = find_builtin_var(gd, "bbox_left");
	N.vx_sprite_height = find_builtin_var(gd, "sprite_height");
	N.vx_y = find_builtin_var(gd, "y");
	int need[] = { N.code_collide, N.f_scr_solid, N.f_other, N.f_iexists, N.f_floor, N.f_round, N.f_abs, N.f_sign,
	               N.obj_movingplatform, N.id_grounded, N.id_platformid, N.id_hsp_carry, N.id_vsp_carry, N.id_vsp,
	               N.id_hsp, N.id_grav, N.id_v_velocity, N.vx_grounded, N.vx_platformid, N.vx_hsp_carry,
	               N.vx_vsp_carry, N.vx_vsp, N.vx_hsp, N.vx_grav, N.vx_v_velocity, N.vx_bbox_bottom, N.vx_bbox_top,
	               N.vx_bbox_right, N.vx_bbox_left, N.vx_sprite_height, N.vx_y, N.f_place_meeting, N.f_instance_place,
	               N.obj_platform, N.vidx_id };
	for (size_t i = 0; i < sizeof need / sizeof need[0]; i++)
		if (need[i] < 0) {
			vm_log("[native] scr_collide: off (item %d not found)", (int)i);
			return;
		}
	if (!getenv("PT_NATIVE_COLLIDE") || atoi(getenv("PT_NATIVE_COLLIDE")) != 0) {
		native_fns[N.code_collide] = native_collide;
		vm_log("[native] scr_collide: on");
	}
}

static void player_init(VM *vm)
{
	GameData *gd = vm->data;
	N.code_solidp = data_find_code(gd, "gml_Script_scr_solid_player");
	N.code_slopep = data_find_code(gd, "gml_Script_check_slope_player");
	N.f_slopep = find_func(gd, "gml_Script_check_slope_player");
	N.f_get_parent = find_func(gd, "object_get_parent");
	N.f_destroy = find_func(gd, "instance_destroy");
	N.obj_ghostwall = data_find_object(gd, "obj_ghostwall");
	N.obj_mach3solid = data_find_object(gd, "obj_mach3solid");
	N.obj_grindrail = data_find_object(gd, "obj_grindrail");
	N.obj_grindrailslope = data_find_object(gd, "obj_grindrailslope");
	static const char *par[5] = { "obj_destructibles", "obj_bigdestructibles", "obj_deadjohnparent", "obj_destroyable3",
	                              "obj_destroyable" };
	for (int i = 0; i < 5; i++)
		N.par_destr[i] = data_find_object(gd, par[i]);
	N.id_state = find_var(gd, "state");
	N.vx_state = find_var_entry(gd, "state");
	N.id_mach3boost = find_var(gd, "spr_mach3boost");
	N.vx_mach3boost = find_var_entry(gd, "spr_mach3boost");
	N.id_taunt = find_var(gd, "tauntstoredstate");
	N.vx_taunt = find_var_entry(gd, "tauntstoredstate");
	N.vx_object_index = find_builtin_var(gd, "object_index");
	int need[] = { N.code_solidp, N.code_slopep, N.f_slopep, N.f_get_parent, N.f_destroy, N.obj_ghostwall, N.obj_mach3solid,
	               N.obj_grindrail, N.obj_grindrailslope, N.par_destr[0], N.par_destr[1], N.par_destr[2], N.par_destr[3],
	               N.par_destr[4], N.id_state, N.vx_state, N.id_mach3boost, N.vx_mach3boost, N.id_taunt, N.vx_taunt, N.vx_object_index,
	               /* from the two above */
	               N.f_place_meeting, N.f_instance_place, N.f_place_list, N.f_list_value, N.f_list_clear, N.obj_solid,
	               N.obj_platform, N.obj_slope, N.g_instancelist, N.f_iexists, N.f_round, N.f_sign, N.id_vsp, N.vx_vsp };
	for (size_t i = 0; i < sizeof need / sizeof need[0]; i++)
		if (need[i] < 0) {
			vm_log("[native] scr_solid_player: off (item %d not found)", (int)i);
			return;
		}
	if (!getenv("PT_NATIVE_SLOPEP") || atoi(getenv("PT_NATIVE_SLOPEP")) != 0) {
		native_fns[N.code_slopep] = native_slopep;
		N.slopep_on = true;
		vm_log("[native] check_slope_player: on");
	}
	if (!getenv("PT_NATIVE_SOLIDP") || atoi(getenv("PT_NATIVE_SOLIDP")) != 0) {
		native_fns[N.code_solidp] = native_solidp;
		vm_log("[native] scr_solid_player: on");
	}
}

/* 5. scr_collide_destructibles(): the player breaking blocks (with (obj_player) { ... }).
 * As the compiled code, section by section: the same calls (queries, vibration, destroys,
 * notification_push) on the same targets in the same order, the same with-blocks (through
 * the runtime's, so self / other are as in the compiled code), the same reads and writes.
 * Two differences change nothing the game can see: a chain of `state == ...` tests reads
 * state once (no call in a chain can change it), and the first section's six offsets are C
 * values instead of the arrays the script builds to hold them (the array owner it sets
 * is still set). */
enum { DV_state, DV_ghostdash, DV_spr_ghostidle, DV_pogo, DV_vsp, DV_hsp, DV_xscale, DV_ratspeed, DV_barrelroll,
       DV_barrelslip, DV_boxxeddash, DV_character, DV_machpunch, DV_thrown, DV_bombup, DV_jumpstop, DV_falling,
       DV_upper, DV_upperend, DV_freefall, DV_hitconn, DV_N };
static const char *const dv_names[DV_N] = {
	"state", "ghostdash", "spr_ghostidle", "pogochargeactive", "vsp", "hsp", "xscale", "ratmount_movespeed",
	"spr_barrelroll", "spr_barrelslipnslide", "boxxeddash", "character", "machpunchAnim", "thrown", "bombup_dir",
	"jumpstop", "falling", "spr_breakdanceuppercut", "spr_breakdanceuppercutend", "freefallsmash", "hit_connected" };
static int dv_id[DV_N], dv_vx[DV_N];
static struct {
	int code, f_newarr, f_vib, f_notif, f_alen, vx_room, vx_image_speed, vx_sprite_index, vx_x, vx_y, vx_oi, str_v;
	int obj_player, obj_destr, obj_bigdestr, obj_900, obj_894, obj_674;
} D;

static inline RValue dget(VM *vm, GMObject *o, int k, int inst) { return sget(vm, o, dv_id[k], dv_vx[k], inst); }
static inline void dset(VM *vm, GMObject *o, int k, int inst, RValue v)   /* takes v */
{
	RValue *p = o ? a_map_get(&o->vars, dv_id[k]) : NULL;
	if (p) {
		a_release(*p);
		*p = v;
	} else {
		A->var_set(vm, dv_vx[k], o, inst, -1, v);
	}
}
static inline RValue bx(VM *vm, GMObject *o) { return A_INST(o) ? a_real(((Instance *)o)->x) : A->var_get(vm, D.vx_x, o, -1, -1); }
static inline RValue by(VM *vm, GMObject *o) { return A_INST(o) ? a_real(((Instance *)o)->y) : A->var_get(vm, D.vx_y, o, -1, -1); }
static inline RValue bspr(VM *vm, GMObject *o)
{
	return A_INST(o) ? a_real(((Instance *)o)->sprite_index) : A->var_get(vm, D.vx_sprite_index, o, -1, -1);
}
static inline RValue add2(VM *vm, RValue a, RValue b) { RValue r = a_arith(vm, A, 0x0c, a, b); a_release(a); a_release(b); return r; }
static inline RValue sub2(VM *vm, RValue a, RValue b) { RValue r = a_arith(vm, A, 0x0d, a, b); a_release(a); a_release(b); return r; }
static inline bool cmpc(RValue a, RValue b, int want)   /* a_compare(a, b) against want: 0 ==, 1 >, 2 >=, 3 <= */
{
	bool ok;
	int c = a_compare(A, a, b, &ok);
	return ok && (want == 0 ? c == 0 : want == 1 ? c > 0 : want == 2 ? c >= 0 : c <= 0);
}
static inline bool is_(RValue v, int64_t c) { return eq(v, a_int64(c)); }
static inline bool truthy(RValue v) { bool b = a_to_bool(v); a_release(v); return b; }
static inline RValue call3(VM *vm, int f, RValue a, RValue b, RValue c)   /* takes all */
{
	RValue argv[3] = { a, b, c };
	RValue r = A->call(vm, f, 3, argv);
	a_release(argv[0]);
	a_release(argv[1]);
	a_release(argv[2]);
	return r;
}
static inline bool pm(VM *vm, RValue x, RValue y, int obj) { return truthy(call3(vm, N.f_place_meeting, x, y, a_int(obj))); }
static inline RValue ip(VM *vm, RValue x, RValue y, int obj) { return call3(vm, N.f_instance_place, x, y, a_int(obj)); }
static inline RValue ipl(VM *vm, RValue x, RValue y, int obj)
{
	RValue argv[5] = { x, y, a_int(obj), list_rv(vm), a_bool(false) };
	RValue n = A->call(vm, N.f_place_list, 5, argv);
	a_release(argv[0]);
	a_release(argv[1]);
	a_release(argv[3]);
	return n;
}
static inline RValue lval(VM *vm, int i) { return call2(vm, N.f_list_value, list_rv(vm), a_real(i)); }
static inline void vib(VM *vm, double s)   /* GamepadSetVibration(0, s, s, 0.5) */
{
	RValue argv[4] = { a_int(0), a_real(s), a_real(s), a_real(0.5) };
	RValue r = A->call(vm, D.f_vib, 4, argv);
	a_release(r);
}
static inline void destroy0(VM *vm) { RValue r = A->call(vm, N.f_destroy, 0, NULL); a_release(r); }
static inline void destroy1(VM *vm, RValue v) { RValue r = call1(vm, N.f_destroy, v); a_release(r); }
static inline RValue other_rv(VM *vm) { return A->call(vm, N.f_other, 0, NULL); }

/* with (target) { ... }: target is taken */
#define WITH(e, target) { AotEnv e; RValue wt_ = (target); bool in_ = A->env_enter(vm, &e, wt_); a_release(wt_); \
	if (in_) do { GMObject *me = vm->self; (void)me;
#define END_WITH(e) } while (A->env_next(vm, &e)); }

static bool native_scd(VM *vm, int argc, RValue *args, RValue *ret)
{
	(void)argc; (void)args;
	WITH(e0, a_int(D.obj_player))
		RValue st, v;
		bool c;
		/* 1. ghost dash, body slams and the like: around the player */
		st = dget(vm, me, DV_state, -1);
		c = false;
		if (is_(st, 92)) {
			v = bspr(vm, me);
			c = eq(v, a_int(1575));
			a_release(v);
		}
		if (!c && truthy(dget(vm, me, DV_ghostdash, -1))) {
			RValue sp = bspr(vm, me), gi = dget(vm, me, DV_spr_ghostidle, -1);
			c = !eq(sp, gi);
			a_release(sp);
			a_release(gi);
		}
		if (!c)
			c = is_(st, 306) || is_(st, 165) || is_(st, 31) || is_(st, 187) || is_(st, 198) || is_(st, 283);
		if (!c && is_(st, 58)) {
			v = dget(vm, me, DV_pogo, -1);
			c = eq(v, a_bool(true));
			a_release(v);
		}
		a_release(st);
		if (c) {
			vm->array_owner = 60458685;
			RValue off[6][2];
			off[5][0] = a_int(0); off[5][1] = a_int(-1);
			off[4][0] = a_int(0); off[4][1] = a_int(1);
			off[3][0] = a_int(0); off[3][1] = sub2(vm, dget(vm, me, DV_vsp, -1), a_int(1));
			off[2][0] = a_int(0); off[2][1] = add2(vm, dget(vm, me, DV_vsp, -1), a_int(1));
			off[1][0] = add2(vm, dget(vm, me, DV_hsp, -1), dget(vm, me, DV_xscale, -1)); off[1][1] = a_int(0);
			off[0][0] = dget(vm, me, DV_xscale, -1); off[0][1] = a_int(0);
			for (int i = 0; i < 6; i++) {
				if (pm(vm, add2(vm, bx(vm, me), copy(off[i][0])), add2(vm, by(vm, me), copy(off[i][1])), D.obj_destr)) {
					RValue num = ipl(vm, add2(vm, bx(vm, me), copy(off[i][0])), add2(vm, by(vm, me), copy(off[i][1])), D.obj_destr);
					for (int j = 0; lt(a_real(j), num); j++) {
						RValue in = lval(vm, j);
						if (!eq(in, a_int(-4)) && !eq(in, a_int(-1)) && !eq(in, a_undef())) {
							WITH(e1, copy(in))
								vib(vm, 0.8);
								destroy0(vm);
							END_WITH(e1)
						}
						a_release(in);
					}
					a_release(num);
					list_clear(vm);
				}
			}
			for (int i = 0; i < 6; i++) {
				a_release(off[i][0]);
				a_release(off[i][1]);
			}
		}
		/* 2. dashing states: the block ahead */
		st = dget(vm, me, DV_state, -1);
		c = is_(st, 211) || is_(st, 301) || is_(st, 34);
		if (!c) {
			v = dget(vm, me, DV_ratspeed, -1);
			c = cmpc(v, a_int(12), 2);
			a_release(v);
		}
		if (!c)
			c = is_(st, 259) || is_(st, 201) || is_(st, 80) || is_(st, 42) || is_(st, 193) || is_(st, 43) || is_(st, 21) ||
			    is_(st, 53) || is_(st, 184) || is_(st, 70) || is_(st, 124) || is_(st, 94) || is_(st, 20);
		if (!c) {
			RValue sp = bspr(vm, me), b = dget(vm, me, DV_barrelroll, -1);
			c = eq(sp, b);
			a_release(b);
			if (!c) {
				b = dget(vm, me, DV_barrelslip, -1);
				c = eq(sp, b);
				a_release(b);
			}
			a_release(sp);
		}
		if (!c)
			c = is_(st, 41) || is_(st, 121) || is_(st, 306) || is_(st, 47);
		if (!c && is_(st, 35))
			c = truthy(dget(vm, me, DV_boxxeddash, -1));
		if (!c && is_(st, 33))
			c = truthy(dget(vm, me, DV_boxxeddash, -1));
		if (!c)
			c = is_(st, 65) || is_(st, 38) || is_(st, 48) || is_(st, 5) || is_(st, 306) || is_(st, 19) || is_(st, 153);
		a_release(st);
		if (c && pm(vm, add2(vm, bx(vm, me), dget(vm, me, DV_hsp, -1)), by(vm, me), D.obj_destr)) {
			RValue ch = dget(vm, me, DV_character, -1), sv = A->str_const(vm, D.str_v);
			bool notv = !eq(ch, sv);
			a_release(ch);
			a_release(sv);
			if (notv) {
				WITH(e1, ip(vm, add2(vm, bx(vm, me), dget(vm, me, DV_hsp, -1)), by(vm, me), D.obj_destr))
					vib(vm, 0.8);
					destroy0(vm);
				END_WITH(e1)
				st = dget(vm, me, DV_state, -1);
				if (is_(st, 104))
					dset(vm, me, DV_machpunch, -1, a_bool(true));
				a_release(st);
			}
		}
		/* 3. thrown: the block behind */
		st = dget(vm, me, DV_state, -1);
		c = false;
		if (is_(st, 107)) {
			v = dget(vm, me, DV_thrown, -1);
			c = eq(v, a_bool(true));
			a_release(v);
		}
		a_release(st);
		if (c && pm(vm, sub2(vm, bx(vm, me), dget(vm, me, DV_hsp, -1)), by(vm, me), D.obj_destr)) {
			WITH(e1, ip(vm, sub2(vm, bx(vm, me), dget(vm, me, DV_hsp, -1)), by(vm, me), D.obj_destr))
				vib(vm, 0.8);
				destroy0(vm);
			END_WITH(e1)
		}
		/* 4. falling onto blocks */
		st = dget(vm, me, DV_state, -1);
		c = is_(st, 47);
		if (!c) { v = bspr(vm, me); c = eq(v, a_int(529)); a_release(v); }
		if (!c) c = is_(st, 198) || is_(st, 306);
		if (!c) { v = bspr(vm, me); c = eq(v, a_int(2609)); a_release(v); }
		if (!c) c = is_(st, 254) || is_(st, 10) || is_(st, 165) || is_(st, 76) || is_(st, 19);
		if (!c && is_(st, 54)) { v = dget(vm, me, DV_bombup, -1); c = eq(v, a_int(1)); a_release(v); }
		a_release(st);
		if (c) {
			v = dget(vm, me, DV_vsp, -1);
			c = cmpc(v, a_int(0), 1);
			a_release(v);
		}
		if (c) {
			RValue vy = a_int(1);
			st = dget(vm, me, DV_state, -1);
			bool big = is_(st, 198);
			if (!big) { v = bspr(vm, me); big = eq(v, a_int(529)) || eq(v, a_int(2609)); a_release(v); }
			a_release(st);
			if (big) {
				a_release(vy);
				vy = dget(vm, me, DV_vsp, -1);
			}
			if (pm(vm, bx(vm, me), add2(vm, by(vm, me), copy(vy)), D.obj_destr)) {
				RValue num = ipl(vm, bx(vm, me), add2(vm, by(vm, me), copy(vy)), D.obj_destr);
				for (int i = 0; lt(a_real(i), num); i++) {
					WITH(e1, lval(vm, i))
						vib(vm, 0.8);
						destroy0(vm);
					END_WITH(e1)
				}
				a_release(num);
				list_clear(vm);
				st = dget(vm, me, DV_state, -1);
				c = is_(st, 10) || is_(st, 254);
				a_release(st);
				if (c) {
					WITH(e1, ip(vm, bx(vm, me), add2(vm, by(vm, me), copy(vy)), D.obj_900))
						vib(vm, 0.8);
						destroy0(vm);
					END_WITH(e1)
					v = dget(vm, me, DV_vsp, -1);
					c = cmpc(v, a_int(-11), 1);
					a_release(v);
					if (c)
						dset(vm, me, DV_vsp, -1, a_int(-11));
					dset(vm, me, DV_jumpstop, -1, a_bool(false));
				}
			}
			a_release(vy);
		}
		/* 5. state 10: the four blocks of obj 900 around */
		st = dget(vm, me, DV_state, -1);
		c = is_(st, 10);
		a_release(st);
		if (c) {
			for (int k = 0; k < 4; k++) {
				RValue px, py;
				if (k == 0) { px = add2(vm, bx(vm, me), dget(vm, me, DV_xscale, -1)); py = by(vm, me); }
				else if (k == 1) { px = bx(vm, me); py = add2(vm, by(vm, me), dget(vm, me, DV_vsp, -1)); }
				else if (k == 2) { px = bx(vm, me); py = add2(vm, by(vm, me), a_int(1)); }
				else { px = bx(vm, me); py = sub2(vm, by(vm, me), a_int(1)); }
				WITH(e1, ip(vm, px, py, D.obj_900))
					destroy0(vm);
					v = dget(vm, vm->other, DV_vsp, -2);
					bool gt11 = cmpc(v, a_int(-11), 1);
					a_release(v);
					if (gt11)
						dset(vm, vm->other, DV_vsp, -2, a_int(-11));
					dset(vm, me, DV_jumpstop, -1, a_bool(false));
				END_WITH(e1)
			}
		}
		/* 6. the platforms under the player start falling */
		{
			RValue num = ipl(vm, bx(vm, me), add2(vm, by(vm, me), a_int(1)), D.obj_894);
			for (int k = 0; lt(a_real(k), num); k++) {
				WITH(e1, lval(vm, k))
					if (!truthy(dget(vm, me, DV_falling, -1))) {
						vm->array_owner = 60358656;
						RValue room = A->var_get(vm, D.vx_room, me, -6, -1);
						RValue arr = call1(vm, D.f_newarr, room);
						RValue r = call2(vm, D.f_notif, a_int64(33), arr);
						a_release(r);
					}
					dset(vm, me, DV_falling, -1, a_bool(true));
					v = dget(vm, me, DV_falling, -1);
					bool f = eq(v, a_bool(true));
					a_release(v);
					if (f) {
						if (A_INST(me))
							((Instance *)me)->image_speed = 0.35;
						else
							A->var_set(vm, D.vx_image_speed, me, -1, -1, a_real(0.35));
					}
				END_WITH(e1)
			}
			a_release(num);
			list_clear(vm);
		}
		/* 7. going up: the blocks above */
		v = dget(vm, me, DV_vsp, -1);
		c = cmpc(v, a_real(0.5), 3);
		a_release(v);
		bool upper = false;
		if (c) {
			st = dget(vm, me, DV_state, -1);
			c = is_(st, 92) || is_(st, 306) || is_(st, 300) || is_(st, 192) || is_(st, 301) || is_(st, 121) || is_(st, 306) ||
			    is_(st, 104) || is_(st, 265) || is_(st, 58);
			if (!c && is_(st, 54)) { v = dget(vm, me, DV_bombup, -1); c = eq(v, a_int(-1)); a_release(v); }
			if (!c)
				c = is_(st, 80) || is_(st, 37) || is_(st, 9) || is_(st, 97) || is_(st, 302) || is_(st, 22) || is_(st, 121) ||
				    is_(st, 306);
			if (!c && is_(st, 80)) {
				RValue sp = bspr(vm, me), b = dget(vm, me, DV_upper, -1);
				c = eq(sp, b);
				a_release(b);
				if (!c) { b = dget(vm, me, DV_upperend, -1); c = eq(sp, b); a_release(b); }
				a_release(sp);
			}
			a_release(st);
		}
		if (c) {
			RValue vy = a_int(-1);
			st = dget(vm, me, DV_state, -1);
			if (is_(st, 80)) {
				RValue sp = bspr(vm, me), b = dget(vm, me, DV_upper, -1);
				upper = eq(sp, b);
				a_release(b);
				if (!upper) { b = dget(vm, me, DV_upperend, -1); upper = eq(sp, b); a_release(b); }
				a_release(sp);
			}
			a_release(st);
			if (upper) {
				a_release(vy);
				vy = dget(vm, me, DV_vsp, -1);
				RValue li = a_int(0);
				RValue cnt = abs_rv(vm, add2(vm, dget(vm, me, DV_vsp, -1), a_int(50)));
				int32_t n = (int32_t)a_to_int(A, cnt);
				a_release(cnt);
				if (n > 0) {
					do {
						destroy1(vm, ip(vm, bx(vm, me), add2(vm, by(vm, me), copy(li)), D.obj_destr));
						RValue nl = sub2(vm, li, a_int(1));
						li = nl;
						n--;
					} while (n != 0);
				}
				a_release(li);
			}
			if (pm(vm, bx(vm, me), add2(vm, by(vm, me), copy(vy)), D.obj_destr)) {
				WITH(e1, ip(vm, bx(vm, me), add2(vm, by(vm, me), copy(vy)), D.obj_destr))
					vib(vm, 0.6);
					destroy0(vm);
					WITH(e2, other_rv(vm))
						st = dget(vm, me, DV_state, -1);
						bool z = !is_(st, 302) && !is_(st, 301) && !is_(st, 97) && !is_(st, 80) && !is_(st, 37);
						a_release(st);
						if (z)
							dset(vm, me, DV_vsp, -1, a_int(0));
						st = dget(vm, me, DV_state, -1);
						z = is_(st, 97);
						a_release(st);
						if (z)
							dset(vm, me, DV_vsp, -1, a_int(-11));
					END_WITH(e2)
				END_WITH(e1)
			}
			a_release(vy);
		}
		/* 8. body slams: everything just under */
		v = dget(vm, me, DV_vsp, -1);
		c = cmpc(v, a_int(0), 2);
		a_release(v);
		if (c) {
			st = dget(vm, me, DV_state, -1);
			c = is_(st, 108) || is_(st, 76) || is_(st, 111) || is_(st, 197);
			if (!c && is_(st, 198)) { v = dget(vm, me, DV_vsp, -1); c = cmpc(v, a_int(0), 2); a_release(v); }
			if (!c && is_(st, 165)) { v = dget(vm, me, DV_vsp, -1); c = cmpc(v, a_int(10), 2); a_release(v); }
			a_release(st);
		}
		if (c && pm(vm, bx(vm, me), add2(vm, add2(vm, by(vm, me), dget(vm, me, DV_vsp, -1)), a_int(2)), D.obj_destr)) {
			RValue num = ipl(vm, bx(vm, me), add2(vm, add2(vm, by(vm, me), dget(vm, me, DV_vsp, -1)), a_int(2)), D.obj_destr);
			for (int j = 0; lt(a_real(j), num); j++)
				destroy1(vm, lval(vm, j));
			a_release(num);
			list_clear(vm);
		}
		/* 9. the metal blocks (obj 674) */
		st = dget(vm, me, DV_state, -1);
		c = is_(st, 108) || is_(st, 76) || is_(st, 111) || is_(st, 165);
		if (!c && is_(st, 198)) { v = dget(vm, me, DV_vsp, -1); c = cmpc(v, a_int(0), 1); a_release(v); }
		a_release(st);
		if (c) {
			RValue vy = a_int(1);
			st = dget(vm, me, DV_state, -1);
			if (is_(st, 198)) {
				a_release(vy);
				vy = add2(vm, dget(vm, me, DV_vsp, -1), a_int(4));
			}
			a_release(st);
			c = pm(vm, bx(vm, me), add2(vm, by(vm, me), copy(vy)), D.obj_674);
			if (c) {
				v = dget(vm, me, DV_freefall, -1);
				bool ff = cmpc(v, a_int(10), 2);
				a_release(v);
				if (!ff) { st = dget(vm, me, DV_state, -1); ff = is_(st, 165) || is_(st, 198); a_release(st); }
				c = ff;
			}
			if (c) {
				WITH(e1, ip(vm, bx(vm, me), add2(vm, by(vm, me), copy(vy)), D.obj_674))
					destroy0(vm);
				END_WITH(e1)
			}
			a_release(vy);
		}
		/* 10. punches and the like: the block ahead (big blocks need a dash) */
		st = dget(vm, me, DV_state, -1);
		c = is_(st, 102) || is_(st, 65) || is_(st, 104) || is_(st, 80);
		a_release(st);
		if (c) {
			WITH(e1, ip(vm, add2(vm, bx(vm, me), dget(vm, me, DV_hsp, -1)), by(vm, me), D.obj_destr))
				bool destroyed = false;
				WITH(e2, other_rv(vm))
					bool a = pm(vm, add2(vm, bx(vm, me), dget(vm, me, DV_hsp, -1)), by(vm, me), D.obj_bigdestr);
					if (a) {
						st = dget(vm, me, DV_state, -1);
						a = !is_(st, 102) && !is_(st, 104) && !is_(st, 65);
						a_release(st);
					}
					if (a) {
						destroy1(vm, other_rv(vm));
						destroyed = true;
					} else {
						GMObject *ot = vm->other;
						RValue oi = A_INST(ot) ? a_real(((Instance *)ot)->object_index) : A->var_get(vm, D.vx_oi, ot, -2, -1);
						bool notbig = !eq(oi, a_int(D.obj_bigdestr));
						a_release(oi);
						if (notbig) {
							destroy1(vm, other_rv(vm));
							destroyed = true;
						}
					}
					if (destroyed) {
						st = dget(vm, me, DV_state, -1);
						bool h = is_(st, 43);
						a_release(st);
						if (h)
							dset(vm, me, DV_hitconn, -1, a_bool(true));
					}
				END_WITH(e2)
			END_WITH(e1)
		}
	END_WITH(e0)
	*ret = a_undef();
	return true;
}
#undef WITH
#undef END_WITH

static void scd_init(VM *vm)
{
	GameData *gd = vm->data;
	D.code = data_find_code(gd, "gml_Script_scr_collide_destructibles");
	D.f_newarr = find_func(gd, "@@NewGMLArray@@");
	D.f_vib = find_func(gd, "gml_Script_GamepadSetVibration");
	D.f_notif = find_func(gd, "gml_Script_notification_push");
	D.vx_room = find_builtin_var(gd, "room");
	D.vx_image_speed = find_builtin_var(gd, "image_speed");
	D.vx_sprite_index = find_builtin_var(gd, "sprite_index");
	D.vx_x = find_builtin_var(gd, "x");
	D.vx_y = find_builtin_var(gd, "y");
	D.vx_oi = find_builtin_var(gd, "object_index");
	D.str_v = -1;
	for (int i = 0; i < gd->nstrings; i++)
		if (gd->strings[i] && strcmp(gd->strings[i], "V") == 0) {
			D.str_v = i;
			break;
		}
	D.obj_player = data_find_object(gd, "obj_player");
	D.obj_destr = data_find_object(gd, "obj_destructibles");
	D.obj_bigdestr = data_find_object(gd, "obj_bigdestructibles");
	/* the other block kinds, by index as the script has them (the code hash pins the data) */
	D.obj_900 = 900;
	D.obj_894 = 894;
	D.obj_674 = 674;
	bool ok = true;
	for (int k = 0; k < DV_N; k++) {
		dv_id[k] = find_var(gd, dv_names[k]);
		dv_vx[k] = find_var_entry(gd, dv_names[k]);
		if (dv_id[k] < 0 || dv_vx[k] < 0) {
			vm_log("[native] scr_collide_destructibles: off (no variable %s)", dv_names[k]);
			ok = false;
		}
	}
	int need[] = { D.code, D.f_newarr, D.f_vib, D.f_notif, D.vx_room, D.vx_image_speed, D.vx_sprite_index, D.vx_x, D.vx_y,
	               D.vx_oi, D.str_v, D.obj_player, D.obj_destr, D.obj_bigdestr, N.f_place_meeting, N.f_instance_place,
	               N.f_place_list, N.f_list_value, N.f_list_clear, N.g_instancelist, N.f_destroy, N.f_other, N.f_abs };
	for (size_t i = 0; i < sizeof need / sizeof need[0]; i++)
		if (need[i] < 0) {
			vm_log("[native] scr_collide_destructibles: off (item %d not found)", (int)i);
			ok = false;
		}
	if (ok && D.obj_player == 600 && D.obj_destr == 611 && D.obj_bigdestr == 612 &&
	    (!getenv("PT_NATIVE_SCD") || atoi(getenv("PT_NATIVE_SCD")) != 0)) {
		native_fns[D.code] = native_scd;
		vm_log("[native] scr_collide_destructibles: on");
	}
}

/* 6. scr_playersounds(): the player's looping sounds (with (obj_player) { ... }, then a part
 * for the calling instance). As the compiled code: the same sound calls, with the same
 * arguments (kinds included), in the same order, the same instance_exists / irandom /
 * scr_transformationcheck calls, the same writes. The difference: the numbers the tests use
 * (state, hsp, vsp, tauntstoredstate, the spr_ variables, x, y, sprite_index, image_index)
 * are read once per instance instead of at every test; nothing the script calls in between
 * can change them (sound calls, instance_exists, irandom, abs, scr_transformationcheck only
 * read). If any of them is not a number on any player, the compiled script runs instead. */
enum { PV_state, PV_hsp, PV_vsp, PV_tss, PV_spr_firemouthend, PV_spr_knightpepstart, PV_spr_rocketstart, PV_spr_mach1,
       PV_spr_mach, PV_spr_crazyrun, PV_spr_tumblestart, PV_spr_tumble, PV_spr_machroll, PV_spr_backslide,
       PV_spr_backslideland, PV_spr_playercorpsesurf, PV_spr_currentplayer, PV_spr_ghostidle, PV_spr_ghostjump,
       PV_spr_mach4,
       PV_NUMN,   /* the ones above: numbers, read once */
       PV_grounded = PV_NUMN, PV_ispeppino, PV_ghostpepper, PV_ghostdash, PV_launched, PV_launch, PV_hamkuffID,
       PV_superslam, PV_transfsnd, PV_tumbleintro,
       PV_burpsnd, PV_voicetransfo, PV_voiceouttransfo, PV_voiceok, PV_voicehurt, PV_uppercut, PV_dive, PV_crouchslide,
       PV_rollgetupsnd, PV_animatronicsnd, PV_dashpad, PV_gallopingsnd, PV_freefallsnd, PV_machsnd, PV_knightslidesnd,
       PV_superjumpsnd, PV_tumblesnd, PV_machrollsnd, PV_suplexdashsnd, PV_gravecorpsesnd, PV_barrelslidesnd,
       PV_waterslidesnd, PV_mrpinchsnd, PV_hamkuffsnd, PV_ratmountmachsnd, PV_ratmountpunchsnd, PV_ratmountgpsnd,
       PV_ratmountballsnd, PV_ratdeflatesnd, PV_cheeseballsnd, PV_boxxedspinsnd, PV_pizzapeppersnd, PV_ghostspeedsnd,
       PV_minigun, PV_ghostdashsnd, PV_noiseSjump, PV_noiseSjumprelease, PV_noisedoublejump, PV_noisepunch,
       PV_bossdeathN, PV_noisemach, PV_divebomb, PV_wallbounce, PV_noisefiremouth, PV_rushdown, PV_minijetpack,
       PV_airspin, PV_noiseanimatronic,
       PV_N };
static const char *const pv_names[PV_N] = {
	"state", "hsp", "vsp", "tauntstoredstate", "spr_firemouthend", "spr_knightpepstart", "spr_rocketstart", "spr_mach1",
	"spr_mach", "spr_crazyrun", "spr_tumblestart", "spr_tumble", "spr_machroll", "spr_backslide", "spr_backslideland",
	"spr_playercorpsesurf", "spr_currentplayer", "spr_ghostidle", "spr_ghostjump", "spr_mach4",
	"grounded", "ispeppino", "ghostpepper", "ghostdash", "launched", "launch", "hamkuffID", "superslameffectid",
	"transformationsnd", "tumbleintro",
	"burpsnd", "snd_voicetransfo", "snd_voiceouttransfo", "snd_voiceok", "snd_voicehurt", "snd_uppercut", "snd_dive",
	"snd_crouchslide", "rollgetupsnd", "animatronicsnd", "snd_dashpad", "gallopingsnd", "freefallsnd", "machsnd",
	"knightslidesnd", "superjumpsnd", "tumblesnd", "machrollsnd", "suplexdashsnd", "gravecorpsesnd", "barrelslidesnd",
	"waterslidesnd", "mrpinchsnd", "hamkuffsnd", "ratmountmachsnd", "ratmountpunchsnd", "ratmountgroundpoundsnd",
	"ratmountballsnd", "ratdeflatesnd", "cheeseballsnd", "boxxedspinsnd", "pizzapeppersnd", "ghostspeedsnd",
	"snd_minigun", "snd_ghostdash", "snd_noiseSjump", "snd_noiseSjumprelease", "snd_noisedoublejump", "snd_noisepunch",
	"snd_bossdeathN", "snd_noisemach", "snd_divebomb", "snd_wallbounce", "snd_noisefiremouth", "snd_rushdown",
	"snd_minijetpack", "snd_airspin", "snd_noiseanimatronic" };
static int pv_id[PV_N], pv_vx[PV_N];
enum { PG_pizzaface, PG_alarmid, PG_alarm, PG_N };
static const char *const pg_names[PG_N] = { "snd_pizzafacemoving", "snd_alarm_baddieID", "snd_alarm" };
static int pg_id[PG_N], pg_vx[PG_N];
static struct {
	int code, f_play, f_isp, f_stop, f_s3d, f_setp, f_getp, f_setpaused, f_getpaused, f_oneshot3d, f_irandom, f_tcheck;
	int s_state, s_ground, s_transfo, s_detransfo, s_wbland;
	int vx_x, vx_y, vx_spr, vx_ystart;
} PS;

static inline RValue pget(VM *vm, GMObject *o, int k) { return sget(vm, o, pv_id[k], pv_vx[k], -1); }
static inline RValue gget(VM *vm, int k)
{
	RValue *p = a_member(vm->global, pg_id[k]);
	if (p) {
		a_retain(*p);
		return *p;
	}
	return A->var_get(vm, pg_vx[k], vm->global, -5, -1);
}
static inline void pset(VM *vm, GMObject *o, int k, RValue v) { sset(vm, o, pv_id[k], pv_vx[k], v); }
/* a builtin read of another instance (inst: the instance operand the compiled code passes) */
static inline RValue ox(VM *vm, GMObject *o, int inst)
{
	return A_INST(o) ? a_real(((Instance *)o)->x) : A->var_get(vm, PS.vx_x, o, inst, -1);
}
static inline RValue oy(VM *vm, GMObject *o, int inst)
{
	return A_INST(o) ? a_real(((Instance *)o)->y) : A->var_get(vm, PS.vx_y, o, inst, -1);
}
static inline RValue ospr(VM *vm, GMObject *o, int inst)
{
	return A_INST(o) ? a_real(((Instance *)o)->sprite_index) : A->var_get(vm, PS.vx_spr, o, inst, -1);
}
static inline bool deq(double a, double b) { return fabs(a - b) <= 0.00001; }
static inline bool dgt(double a, double b) { return !deq(a, b) && a > b; }
static inline void drop(RValue r) { a_release(r); }
static inline bool exists(VM *vm, RValue v) { return truthy(call1(vm, N.f_iexists, v)); }

/* the sound calls; s: the instance handle (taken) */
static inline void s_play(VM *vm, RValue s) { drop(call1(vm, PS.f_play, s)); }
static inline bool s_isp(VM *vm, RValue s) { return truthy(call1(vm, PS.f_isp, s)); }
static inline void s_stop(VM *vm, RValue s, bool now) { drop(call2(vm, PS.f_stop, s, a_bool(now))); }
static inline void s_paused(VM *vm, RValue s, bool p) { drop(call2(vm, PS.f_setpaused, s, a_bool(p))); }
static inline bool s_getpaused(VM *vm, RValue s) { return truthy(call1(vm, PS.f_getpaused, s)); }
static inline void s_3d(VM *vm, RValue s, RValue x, RValue y) { drop(call3(vm, PS.f_s3d, s, x, y)); }
static inline void s_param(VM *vm, RValue s, int name, RValue v)   /* (s, name, v, true); takes s, v */
{
	RValue argv[4] = { s, A->str_const(vm, name), v, a_bool(true) };
	RValue r = A->call(vm, PS.f_setp, 4, argv);
	a_release(argv[0]);
	a_release(argv[1]);
	a_release(argv[2]);
	a_release(r);
}
static inline void oneshot(VM *vm, int name, double x, double y)
{
	drop(call3(vm, PS.f_oneshot3d, A->str_const(vm, name), a_real(x), a_real(y)));
}

static bool psnd_load(GMObject *o, double *v)   /* the numbers; false: one is not */
{
	if (!A_INST(o))
		return false;
	for (int k = 0; k < PV_NUMN; k++) {
		RValue *p = a_member(o, pv_id[k]);
		if (!p || !a_is_number(*p))
			return false;
		v[k] = a_to_real(A, *p);
	}
	return true;
}

/* with (target) { ... }: target is taken (as scr_collide_destructibles') */
#define WITH(e, target) { AotEnv e; RValue wt_ = (target); bool in_ = A->env_enter(vm, &e, wt_); a_release(wt_); \
	if (in_) do { GMObject *me = vm->self; (void)me;
#define END_WITH(e) } while (A->env_next(vm, &e)); }

static bool caught_pc;   /* see the animatronic sound at the end of native_psnd */

static bool native_psnd(VM *vm, int argc, RValue *args, RValue *ret)
{
	(void)argc;
	(void)args;
	if (!a_member(vm->global, pg_id[PG_pizzaface]) || !a_member(vm->global, pg_id[PG_alarmid]) ||
	    !a_member(vm->global, pg_id[PG_alarm]))
		return false;
	double v[PV_NUMN];
	{   /* every player first: decline before anything happens */
		AotEnv e;
		if (A->env_enter(vm, &e, a_int(600)))
			do {
				if (!psnd_load(vm->self, v)) {
					A->env_leave(vm, &e);
					return false;
				}
			} while (A->env_next(vm, &e));
	}
#define P(k) pget(vm, me, PV_##k)
#define TB(k) truthy(pget(vm, me, PV_##k))
#define ST v[PV_state]
#define TSS v[PV_tss]
#define SPR(k) v[PV_spr_##k]
#define XY a_real(X), a_real(Y)
#define XYV a_real(X + v[PV_hsp]), a_real(Y + v[PV_vsp])
/* the common shape: while cond, start it if it isn't playing and move it; else stop it */
#define LOOP(cond, k, pos) do { if (cond) { if (!s_isp(vm, P(k))) s_play(vm, P(k)); s_3d(vm, P(k), pos); } \
	else s_stop(vm, P(k), true); } while (0)
	WITH(e, a_int(600))
		psnd_load(me, v);
		Instance *pi = (Instance *)me;
		double X = pi->x, Y = pi->y, spr = pi->sprite_index, img = pi->image_index;
		/* Pizzaface */
		if (exists(vm, a_int(801))) {
			if (!s_isp(vm, gget(vm, PG_pizzaface)))
				s_play(vm, gget(vm, PG_pizzaface));
			WITH(e2, a_int(801))
				s_3d(vm, gget(vm, PG_pizzaface), ox(vm, me, -1), oy(vm, me, -1));
			END_WITH(e2)
		} else {
			s_stop(vm, gget(vm, PG_pizzaface), true);
		}
		if (deq(ST, 146) && deq(spr, SPR(firemouthend)) && dgt(img, 8) && !s_isp(vm, P(burpsnd))) {
			s_play(vm, P(burpsnd));
			s_3d(vm, P(burpsnd), XY);
		}
		/* the alarm follows its baddie */
		{
			RValue id = gget(vm, PG_alarmid);
			bool set = !eq(id, a_int(-4));
			a_release(id);
			if (set) {
				if (!exists(vm, gget(vm, PG_alarmid))) {
					sset(vm, vm->global, pg_id[PG_alarmid], pg_vx[PG_alarmid], a_int(-4));
					s_stop(vm, gget(vm, PG_alarm), true);
				} else {
					RValue i1 = gget(vm, PG_alarmid);
					GMObject *t = A->resolve(vm, i1);
					a_release(i1);
					RValue yy = oy(vm, t, 0);
					RValue i2 = gget(vm, PG_alarmid);
					t = A->resolve(vm, i2);
					a_release(i2);
					RValue xx = ox(vm, t, 0);
					s_3d(vm, gget(vm, PG_alarm), xx, yy);
				}
			}
		}
		/* transformations */
		if (!deq(ST, 150) && !deq(spr, SPR(knightpepstart)) && !deq(ST, 52) && !deq(ST, 61) && !deq(ST, 297) &&
		    !deq(ST, 296) && !deq(ST, 112) && !deq(ST, 98) && !deq(ST, 59) && !deq(ST, 89) && !deq(ST, 9)) {
			if (!truthy(A->call(vm, PS.f_tcheck, 0, NULL))) {
				if (!TB(transfsnd)) {
					pset(vm, me, PV_transfsnd, a_bool(true));
					if (cmpc(call1(vm, PS.f_irandom, a_int(100)), a_int(70), 3))
						s_play(vm, P(voicetransfo));
					oneshot(vm, PS.s_transfo, X, Y);
				}
			} else if (TB(transfsnd)) {
				pset(vm, me, PV_transfsnd, a_bool(false));
				if (cmpc(call1(vm, PS.f_irandom, a_int(100)), a_int(70), 3))
					s_play(vm, P(voiceouttransfo));
				oneshot(vm, PS.s_detransfo, X, Y);
			}
		}
		{
			static const int follow[] = { PV_voiceouttransfo, PV_voicetransfo, PV_voiceok, PV_voicehurt, PV_uppercut,
			                              PV_dive, PV_crouchslide, PV_rollgetupsnd, PV_animatronicsnd, PV_dashpad,
			                              PV_gallopingsnd };
			for (size_t i = 0; i < sizeof follow / sizeof follow[0]; i++)
				s_3d(vm, pget(vm, me, follow[i]), XY);
		}
		/* free fall */
		if (deq(ST, 108) || deq(ST, 122) || deq(ST, 76) || (deq(ST, 61) && deq(TSS, 76))) {
			if (!s_isp(vm, P(freefallsnd)))
				s_play(vm, P(freefallsnd));
			s_paused(vm, P(freefallsnd), false);
			s_3d(vm, P(freefallsnd), XY);
		} else {
			s_stop(vm, P(freefallsnd), true);
		}
		/* mach run */
		if ((TB(ispeppino) && (deq(ST, 104) || deq(ST, 121) || deq(ST, 37))) ||
		    (deq(ST, 184) && !deq(spr, SPR(rocketstart)))) {
			s_paused(vm, P(machsnd), false);
			if (!s_isp(vm, P(machsnd)))
				s_play(vm, P(machsnd));
			int s = 0;
			if (deq(ST, 104) && deq(spr, SPR(mach1)) && TB(grounded))
				s = 1;
			else if ((deq(ST, 104) && deq(spr, SPR(mach))) || deq(ST, 37))
				s = 2;
			else if (deq(ST, 121) && !deq(spr, SPR(crazyrun)))
				s = 3;
			else if (deq(spr, SPR(crazyrun)))
				s = 4;
			if (deq(ST, 184))
				s = 4;
			s_3d(vm, P(machsnd), XY);
			s_param(vm, P(machsnd), PS.s_state, a_int(s));
		} else {
			s_stop(vm, P(machsnd), true);
		}
		/* knight slide */
		if ((deq(ST, 38) && TB(grounded) && dgt(v[PV_vsp], 0)) || deq(ST, 78) ||
		    (deq(ST, 211) && TB(grounded) && dgt(v[PV_vsp], 0) && deq(spr, 2312))) {
			if (!s_isp(vm, P(knightslidesnd)))
				s_play(vm, P(knightslidesnd));
			s_3d(vm, P(knightslidesnd), XY);
		} else if (s_isp(vm, P(knightslidesnd))) {
			s_stop(vm, P(knightslidesnd), true);
		}
		/* super jump */
		if (TB(ispeppino)) {
			if (deq(ST, 99)) {
				if (!s_isp(vm, P(superjumpsnd))) {
					s_param(vm, P(superjumpsnd), PS.s_state, a_int(0));
					s_play(vm, P(superjumpsnd));
				}
			} else if (deq(ST, 97)) {
				s_param(vm, P(superjumpsnd), PS.s_state, a_int(1));
			} else {
				bool st;
				if (s_isp(vm, P(superjumpsnd))) {
					RValue pr = call2(vm, PS.f_getp, P(superjumpsnd), A->str_const(vm, PS.s_state));
					bool ok;
					int c = a_compare(A, pr, a_int(1), &ok);
					a_release(pr);
					st = ok && c < 0;
				} else {
					st = false;
				}
				if (st)
					s_stop(vm, P(superjumpsnd), true);
				else if (!s_isp(vm, P(superjumpsnd)))
					s_param(vm, P(superjumpsnd), PS.s_state, a_int(0));
			}
			if (deq(spr, 1112) || deq(spr, 420))
				s_stop(vm, P(superjumpsnd), true);
			if (s_isp(vm, P(superjumpsnd)))
				s_3d(vm, P(superjumpsnd), XY);
		} else {
			s_stop(vm, P(superjumpsnd), true);
		}
		/* tumble */
		if (deq(spr, SPR(tumblestart)) || deq(spr, SPR(tumble))) {
			if (!s_isp(vm, P(tumblesnd))) {
				s_play(vm, P(tumblesnd));
				s_param(vm, P(tumblesnd), PS.s_state, a_int(0));
				if (deq(spr, SPR(tumblestart)))
					pset(vm, me, PV_tumbleintro, a_bool(true));
			}
			if (deq(spr, SPR(tumble)) && !TB(tumbleintro))
				s_param(vm, P(tumblesnd), PS.s_state, a_int(1));
			s_3d(vm, P(tumblesnd), XY);
		} else {
			if (s_isp(vm, P(tumblesnd))) {
				s_param(vm, P(tumblesnd), PS.s_state, a_int(2));
				s_3d(vm, P(tumblesnd), XY);
			}
			pset(vm, me, PV_tumbleintro, a_bool(false));
		}
		LOOP(deq(spr, SPR(machroll)) || deq(spr, SPR(backslide)) || deq(spr, SPR(backslideland)), machrollsnd, XY);
		if (s_isp(vm, P(suplexdashsnd))) {
			if (!deq(ST, 42))
				s_stop(vm, P(suplexdashsnd), true);
			s_3d(vm, P(suplexdashsnd), XY);
		}
		LOOP(deq(ST, 211) && deq(spr, SPR(playercorpsesurf)) && TB(grounded) && dgt(v[PV_vsp], 0), gravecorpsesnd, XYV);
		LOOP((deq(ST, 116) && TB(grounded) && dgt(v[PV_vsp], 0)) || deq(spr, 4411), barrelslidesnd, XYV);
		LOOP(deq(ST, 94) && deq(spr, SPR(currentplayer)), waterslidesnd, XYV);
		/* Mr. Pinch */
		if (deq(ST, 214)) {
			if (!s_isp(vm, P(mrpinchsnd)))
				s_play(vm, P(mrpinchsnd));
			s_param(vm, P(mrpinchsnd), PS.s_state, a_int(0));
			s_3d(vm, P(mrpinchsnd), XYV);
		} else if (s_isp(vm, P(mrpinchsnd))) {
			s_param(vm, P(mrpinchsnd), PS.s_state, a_int(1));
			s_3d(vm, P(mrpinchsnd), XYV);
		}
		/* ham cuffs */
		{
			RValue hid = P(hamkuffID);
			bool on = !eq(hid, a_int(-4));
			a_release(hid);
			if (on && exists(vm, P(hamkuffID)) && !TB(launched)) {
				if (!s_isp(vm, P(hamkuffsnd)))
					s_play(vm, P(hamkuffsnd));
				s_param(vm, P(hamkuffsnd), PS.s_state, a_int(TB(launch) ? 1 : 0));
				s_3d(vm, P(hamkuffsnd), XYV);
			} else {
				if (s_isp(vm, P(hamkuffsnd))) {
					s_param(vm, P(hamkuffsnd), PS.s_state, a_int(2));
					s_3d(vm, P(hamkuffsnd), XYV);
				}
				pset(vm, me, PV_hamkuffID, a_int(-4));
			}
		}
		/* rat mount */
		if ((deq(ST, 191) || deq(ST, 192)) && (deq(spr, 3896) || deq(spr, 2453) || deq(spr, 3684) || deq(spr, 4236) ||
		                                       deq(spr, 1171) || deq(spr, 3570))) {
			if (!s_isp(vm, P(ratmountmachsnd)))
				s_play(vm, P(ratmountmachsnd));
			int s = (deq(spr, 2453) || deq(spr, 1171) || deq(spr, 3684) || deq(spr, 3570)) ? 1 : 0;
			s_param(vm, P(ratmountmachsnd), PS.s_state, a_int(s));
			s_param(vm, P(ratmountmachsnd), PS.s_ground, a_int(TB(grounded) ? 1 : 0));
			s_3d(vm, P(ratmountmachsnd), XYV);
		} else {
			s_stop(vm, P(ratmountmachsnd), true);
		}
		LOOP(deq(ST, 259), ratmountpunchsnd, XYV);
		if (deq(ST, 198) && deq(spr, 3916)) {
			if (!s_isp(vm, P(ratmountgpsnd)))
				s_play(vm, P(ratmountgpsnd));
			int s = exists(vm, P(superslam)) ? 1 : 0;
			s_param(vm, P(ratmountgpsnd), PS.s_state, a_int(s));
			s_3d(vm, P(ratmountgpsnd), XYV);
		} else {
			s_stop(vm, P(ratmountgpsnd), true);
		}
		LOOP(deq(ST, 225) && TB(ispeppino), animatronicsnd, XYV);
		/* the rat ball and the deflating rat: other objects */
		if (exists(vm, a_int(325))) {
			if (!s_isp(vm, P(ratmountballsnd)))
				s_play(vm, P(ratmountballsnd));
			GMObject *t = A->scope_target(vm, 325);
			RValue yy = add2(vm, oy(vm, t, 325), sget(vm, t, pv_id[PV_vsp], pv_vx[PV_vsp], 325));
			t = A->scope_target(vm, 325);
			RValue xx = add2(vm, ox(vm, t, 325), sget(vm, t, pv_id[PV_hsp], pv_vx[PV_hsp], 325));
			s_3d(vm, P(ratmountballsnd), xx, yy);
		} else {
			s_stop(vm, P(ratmountballsnd), true);
		}
		if (exists(vm, a_int(290))) {
			if (!s_isp(vm, P(ratdeflatesnd)))
				s_play(vm, P(ratdeflatesnd));
			RValue yy = oy(vm, A->scope_target(vm, 290), 290);
			RValue xx = ox(vm, A->scope_target(vm, 290), 290);
			s_3d(vm, P(ratdeflatesnd), xx, yy);
		} else {
			s_stop(vm, P(ratdeflatesnd), true);
		}
		LOOP(deq(ST, 21) && TB(grounded) && dgt(v[PV_vsp], 0), cheeseballsnd, XYV);
		/* galloping */
		if (deq(ST, 31) && dgt(fabs(v[PV_hsp]), 8) && TB(grounded)) {
			if (!s_isp(vm, P(gallopingsnd)))
				s_play(vm, P(gallopingsnd));
		} else if (s_isp(vm, P(gallopingsnd))) {
			s_stop(vm, P(gallopingsnd), true);
		}
		LOOP(deq(ST, 34), boxxedspinsnd, XYV);
		if (s_isp(vm, P(pizzapeppersnd))) {
			if (deq(ST, 254)) {
				s_param(vm, P(pizzapeppersnd), PS.s_state, a_int(0));
				s_3d(vm, P(pizzapeppersnd), XYV);
			} else {
				s_param(vm, P(pizzapeppersnd), PS.s_state, a_int(1));
			}
		}
		/* ghost */
		if (deq(ST, 16) && !deq(spr, SPR(ghostidle)) && !deq(spr, SPR(ghostjump)) && (!TB(ispeppino) || TB(ghostdash))) {
			if (!s_isp(vm, P(ghostspeedsnd)))
				s_play(vm, P(ghostspeedsnd));
			int s = 0;
			RValue gp = P(ghostpepper);
			if (eq(gp, a_int(1)))
				s = 1;
			else if (eq(gp, a_int(2)))
				s = 2;
			else if (cmpc(gp, a_int(3), 2))
				s = 3;
			a_release(gp);
			s_3d(vm, P(ghostspeedsnd), XY);
			s_param(vm, P(ghostspeedsnd), PS.s_state, a_int(s));
		} else if (s_isp(vm, P(ghostspeedsnd))) {
			s_stop(vm, P(ghostspeedsnd), false);
		}
		if (!TB(ispeppino)) {   /* the Noise */
			if (deq(spr, 1327) || deq(spr, 3838)) {
				if (!s_isp(vm, P(minigun)))
					s_play(vm, P(minigun));
				s_3d(vm, P(minigun), XY);
				s_param(vm, P(minigun), PS.s_state, a_int(0));
			} else if (s_isp(vm, P(minigun))) {
				s_param(vm, P(minigun), PS.s_state, a_int(1));
			}
			if (deq(ST, 16) || (deq(ST, 61) && deq(TSS, 16))) {
				RValue s = P(ghostpepper);
				if (cmpc(s, a_int(2), 1)) {
					a_release(s);
					s = a_int(2);
				}
				s_3d(vm, P(ghostdashsnd), XY);
				s_param(vm, P(ghostdashsnd), PS.s_state, s);
			} else {
				s_stop(vm, P(ghostdashsnd), true);
			}
			if (deq(ST, 99)) {
				if (!s_isp(vm, P(noiseSjump)))
					s_play(vm, P(noiseSjump));
			} else {
				s_stop(vm, P(noiseSjump), true);
			}
			s_3d(vm, P(noiseSjump), XY);
			s_3d(vm, P(noiseSjumprelease), XY);
			s_3d(vm, P(noisedoublejump), XY);
			s_3d(vm, P(noisepunch), XY);
			s_3d(vm, P(bossdeathN), XY);
			if (deq(spr, 420))
				s_stop(vm, P(noiseSjumprelease), true);
			if (deq(ST, 104) || deq(ST, 121) || deq(ST, 37)) {
				if (!s_isp(vm, P(noisemach)))
					s_play(vm, P(noisemach));
				int s = 0;
				if (deq(ST, 104) || deq(ST, 37))
					s = 1;
				else if (deq(ST, 121) && !deq(spr, SPR(crazyrun)))
					s = 2;
				else if (deq(spr, SPR(crazyrun)))
					s = 3;
				s_3d(vm, P(noisemach), XY);
				s_param(vm, P(noisemach), PS.s_state, a_int(s));
				s_param(vm, P(noisemach), PS.s_ground, a_int(TB(grounded) || deq(ST, 37) ? 1 : 0));
			} else {
				s_stop(vm, P(noisemach), true);
			}
			/* divebomb / wall bounce */
			if (deq(ST, 306) || (deq(ST, 61) && deq(TSS, 306))) {
				if (!deq(spr, 2417) && !deq(spr, 118) && !deq(spr, 636)) {
					if (s_isp(vm, P(divebomb)))
						s_stop(vm, P(divebomb), true);
					if (!s_isp(vm, P(wallbounce)) && !s_getpaused(vm, P(wallbounce)))
						s_play(vm, P(wallbounce));
					if (s_getpaused(vm, P(wallbounce)))
						s_paused(vm, P(wallbounce), false);
					s_3d(vm, P(wallbounce), XY);
				} else {
					if (s_isp(vm, P(wallbounce)))
						s_stop(vm, P(wallbounce), true);
					if (!s_isp(vm, P(divebomb)))
						s_play(vm, P(divebomb));
					s_3d(vm, P(divebomb), XY);
					s_param(vm, P(divebomb), PS.s_state, a_int(!TB(grounded) ? 0 : 1));
				}
			} else {
				if (deq(ST, 84) && deq(TSS, 306))
					s_paused(vm, P(wallbounce), true);
				else if (s_isp(vm, P(wallbounce)))
					s_stop(vm, P(wallbounce), true);
				if (s_isp(vm, P(divebomb)))
					s_stop(vm, P(divebomb), true);
			}
			if (deq(ST, 10) && deq(spr, 1908)) {
				if (!s_isp(vm, P(noisefiremouth)))
					s_play(vm, P(noisefiremouth));
				s_3d(vm, P(noisefiremouth), XY);
			} else if (s_isp(vm, P(noisefiremouth))) {
				s_stop(vm, P(noisefiremouth), false);
			}
			LOOP(deq(spr, 1459), rushdown, XY);
			if (deq(ST, 35)) {
				if (deq(spr, 4140) && !s_isp(vm, P(minijetpack)))
					s_play(vm, P(minijetpack));
				s_3d(vm, P(minijetpack), XY);
				s_param(vm, P(minijetpack), PS.s_state, a_int(deq(spr, 4140) ? 0 : 1));
			} else if (s_isp(vm, P(minijetpack))) {
				s_param(vm, P(minijetpack), PS.s_state, a_int(1));
			}
			if ((deq(spr, 420) || deq(spr, 2483)) &&
			    (deq(ST, 104) || deq(ST, 121) || ((deq(TSS, 104) || deq(TSS, 121)) && deq(ST, 61)))) {
				if (!s_isp(vm, P(airspin)))
					s_play(vm, P(airspin));
				s_3d(vm, P(airspin), XY);
			} else if (s_isp(vm, P(airspin))) {
				if (deq(spr, SPR(mach)) || deq(spr, SPR(mach4)) || deq(spr, SPR(crazyrun)))
					oneshot(vm, PS.s_wbland, X, Y);
				s_stop(vm, P(airspin), true);
			}
		} else {   /* Peppino: the Noise's sounds off */
			s_stop(vm, P(divebomb), true);
			if (s_getpaused(vm, P(wallbounce)))
				s_paused(vm, P(wallbounce), false);
			s_stop(vm, P(wallbounce), true);
			s_stop(vm, P(noisemach), true);
			s_stop(vm, P(noiseSjump), true);
			s_stop(vm, P(minigun), true);
			s_stop(vm, P(noisefiremouth), true);
			s_stop(vm, P(airspin), true);
			s_stop(vm, P(minijetpack), true);
		}
	END_WITH(e)
	/* the calling instance: the animatronic sound follows whatever makes it */
	{
		GMObject *me = vm->self;
		if (exists(vm, a_int(370)) &&
		    (!exists(vm, a_int(291)) || cmpc(ospr(vm, A->scope_target(vm, 291), 291), a_int(825), 0))) {
			if (!s_isp(vm, P(noiseanimatronic)))
				s_play(vm, P(noiseanimatronic));
			GMObject *t = A->scope_target(vm, 370);
			RValue yy = A_INST(t) ? a_real(((Instance *)t)->ystart) : A->var_get(vm, PS.vx_ystart, t, 370, -1);
			RValue xx = ox(vm, A->scope_target(vm, 370), 370);
			s_3d(vm, P(noiseanimatronic), xx, yy);
		} else {
			/* On PC a caught Peppino (state 225) gets this loop, the Noise's, on top of his own:
			 * the script does not ask who the player is. Here each plays only their own (asked for
			 * by the user; PT_CAUGHT_PC=1 plays both, as the script does). */
			RValue st = P(state);
			bool c = is_(st, 225) && (caught_pc || !TB(ispeppino));
			a_release(st);
			if (c && !exists(vm, a_int(370)) &&
			    (!exists(vm, a_int(291)) || cmpc(ospr(vm, A->scope_target(vm, 291), 291), a_int(825), 0))) {
				if (!s_isp(vm, P(noiseanimatronic)))
					s_play(vm, P(noiseanimatronic));
				RValue yy = oy(vm, me, -1), xx = ox(vm, me, -1);
				s_3d(vm, P(noiseanimatronic), xx, yy);
			} else if (exists(vm, a_int(546))) {
				GMObject *t = A->scope_target(vm, 546);
				RValue s1 = ospr(vm, t, 546);
				bool on = cmpc(s1, a_int(3138), 0);
				if (!on) {
					RValue s2 = ospr(vm, A->scope_target(vm, 546), 546);
					on = cmpc(s2, a_int(1013), 0);
				}
				if (on) {
					if (!s_isp(vm, P(noiseanimatronic)))
						s_play(vm, P(noiseanimatronic));
					RValue yy = oy(vm, A->scope_target(vm, 546), 546);
					RValue xx = ox(vm, A->scope_target(vm, 546), 546);
					s_3d(vm, P(noiseanimatronic), xx, yy);
				} else {
					s_stop(vm, P(noiseanimatronic), true);
				}
			} else if (exists(vm, a_int(1))) {
				if (!s_isp(vm, P(noiseanimatronic)))
					s_play(vm, P(noiseanimatronic));
				RValue yy = oy(vm, A->scope_target(vm, 1), 1);
				RValue xx = ox(vm, A->scope_target(vm, 1), 1);
				s_3d(vm, P(noiseanimatronic), xx, yy);
			} else {
				s_stop(vm, P(noiseanimatronic), true);
			}
		}
	}
#undef P
#undef TB
#undef ST
#undef TSS
#undef SPR
#undef XY
#undef XYV
#undef LOOP
#undef WITH
#undef END_WITH
	*ret = a_undef();
	return true;
}

/* PT_PSND_FUZZ=seed (a test): before each scr_playersounds call the player's state,
 * sprite and flags are set to random values from the ones the script tests, the script runs
 * (the native one, or with PT_NATIVE_PSND=0 the compiled one), and the real values are put
 * back, so every branch runs while the game plays on as before. Two runs with the same
 * seed, native and compiled, must make the same sound calls. */
static uint32_t psnd_rng;
static int psnd_fuzz_on, psnd_fuzz_native, psnd_fuzz_fn;
static long psnd_fuzz_calls, psnd_fuzz_declined;
static uint32_t prand(void) { psnd_rng = psnd_rng * 1103515245u + 12345u; return psnd_rng >> 8; }

static bool psnd_decline(VM *vm, int argc, RValue *args, RValue *ret)   /* the compiled one runs */
{
	(void)vm, (void)argc, (void)args, (void)ret;
	return false;
}

static bool psnd_fuzz(VM *vm, int argc, RValue *args, RValue *ret)
{
	static const int st[] = { 146, 150, 52, 61, 297, 296, 112, 98, 59, 89, 9, 108, 122, 76, 104, 121, 37, 184, 38, 78,
	                          211, 99, 97, 42, 116, 94, 214, 191, 192, 198, 225, 21, 31, 34, 254, 16, 306, 84, 10, 35,
	                          259, 0, 1, 2 };
	static const int sp[] = { 420, 1112, 2312, 4411, 3896, 2453, 3684, 4236, 1171, 3570, 3916, 1327, 3838, 2417, 118,
	                          636, 1908, 1459, 4140, 2483, 825 };
	static const int flags[] = { PV_grounded, PV_ispeppino, PV_ghostdash, PV_launched, PV_launch, PV_transfsnd,
	                             PV_tumbleintro };
	GMObject *me = vm->self;
	if (!A_INST(me))
		return false;
	Instance *pi = (Instance *)me;
	enum { NF = 7 };
	RValue save_st = pget(vm, me, PV_state), save_tss = pget(vm, me, PV_tss), save_vsp = pget(vm, me, PV_vsp),
	       save_hsp = pget(vm, me, PV_hsp), save_gp = pget(vm, me, PV_ghostpepper), save_f[NF];
	int save_spr = pi->sprite_index;
	double save_img = pi->image_index;
	for (int i = 0; i < NF; i++)
		save_f[i] = pget(vm, me, flags[i]);
	/* the forced values */
	uint32_t r = prand();
	int pick = (int)(r % 4);
	double fst = pick == 0 ? (double)(prand() % 320) : st[prand() % (sizeof st / sizeof st[0])];
	pset(vm, me, PV_state, a_real(fst));
	pset(vm, me, PV_tss, a_real(prand() % 3 ? st[prand() % (sizeof st / sizeof st[0])] : 0));
	pset(vm, me, PV_vsp, a_real((double)(int)(prand() % 9) - 4));
	pset(vm, me, PV_hsp, a_real((double)(int)(prand() % 25) - 12));
	pset(vm, me, PV_ghostpepper, a_real(prand() % 5));
	static const int sprk[] = { PV_spr_firemouthend, PV_spr_knightpepstart, PV_spr_rocketstart, PV_spr_mach1, PV_spr_mach,
	                            PV_spr_crazyrun, PV_spr_tumblestart, PV_spr_tumble, PV_spr_machroll, PV_spr_backslide,
	                            PV_spr_backslideland, PV_spr_playercorpsesurf, PV_spr_currentplayer, PV_spr_ghostidle,
	                            PV_spr_ghostjump, PV_spr_mach4 };
	int fspr;
	if (prand() % 2) {
		RValue sv = pget(vm, me, sprk[prand() % (sizeof sprk / sizeof sprk[0])]);
		fspr = (int)a_to_real(A, sv);
		a_release(sv);
	} else {
		fspr = sp[prand() % (sizeof sp / sizeof sp[0])];
	}
	pi->sprite_index = fspr;
	pi->image_index = prand() % 12;
	for (int i = 0; i < NF; i++)
		pset(vm, me, flags[i], a_bool(prand() % 2));
	/* the script */
	psnd_fuzz_calls++;
	bool done = false;
	if (psnd_fuzz_native) {
		done = native_psnd(vm, argc, args, ret);
		if (!done)
			psnd_fuzz_declined++;
	}
	if (!done) {
		native_fns[PS.code] = psnd_decline;   /* (not NULL: the runtime keeps which codes have one) */
		*ret = A->call(vm, psnd_fuzz_fn, 0, NULL);
		native_fns[PS.code] = psnd_fuzz;
	}
	/* the real values back (the script may have written the flags: theirs is dropped) */
	pset(vm, me, PV_state, save_st);
	pset(vm, me, PV_tss, save_tss);
	pset(vm, me, PV_vsp, save_vsp);
	pset(vm, me, PV_hsp, save_hsp);
	pset(vm, me, PV_ghostpepper, save_gp);
	for (int i = 0; i < NF; i++)
		pset(vm, me, flags[i], save_f[i]);
	pi->sprite_index = save_spr;
	pi->image_index = save_img;
	if (psnd_fuzz_calls % 400 == 0)
		fprintf(stderr, "[psnd] fuzz: %ld calls, %ld declined by the native\n", psnd_fuzz_calls, psnd_fuzz_declined);
	return true;
}

static int find_string(GameData *gd, const char *s)
{
	for (int i = 0; i < gd->nstrings; i++)
		if (gd->strings[i] && strcmp(gd->strings[i], s) == 0)
			return i;
	return -1;
}

static void psnd_init(VM *vm)
{
	caught_pc = getenv("PT_CAUGHT_PC") && atoi(getenv("PT_CAUGHT_PC")) != 0;
	GameData *gd = vm->data;
	PS.code = data_find_code(gd, "gml_Script_scr_playersounds");
	PS.f_play = find_func(gd, "fmod_event_instance_play");
	PS.f_isp = find_func(gd, "fmod_event_instance_is_playing");
	PS.f_stop = find_func(gd, "fmod_event_instance_stop");
	PS.f_s3d = find_func(gd, "fmod_event_instance_set_3d_attributes");
	PS.f_setp = find_func(gd, "fmod_event_instance_set_parameter");
	PS.f_getp = find_func(gd, "fmod_event_instance_get_parameter");
	PS.f_setpaused = find_func(gd, "fmod_event_instance_set_paused");
	PS.f_getpaused = find_func(gd, "fmod_event_instance_get_paused");
	PS.f_oneshot3d = find_func(gd, "fmod_event_one_shot_3d");
	PS.f_irandom = find_func(gd, "irandom");
	PS.f_tcheck = find_func(gd, "gml_Script_scr_transformationcheck");
	PS.s_state = find_string(gd, "state");
	PS.s_ground = find_string(gd, "ground");
	PS.s_transfo = find_string(gd, "event:/sfx/misc/transfo");
	PS.s_detransfo = find_string(gd, "event:/sfx/misc/detransfo");
	PS.s_wbland = find_string(gd, "event:/sfx/playerN/wallbounceland");
	PS.vx_x = find_builtin_var(gd, "x");
	PS.vx_y = find_builtin_var(gd, "y");
	PS.vx_spr = find_builtin_var(gd, "sprite_index");
	PS.vx_ystart = find_builtin_var(gd, "ystart");
	bool ok = true;
	for (int k = 0; k < PV_N; k++) {
		pv_id[k] = find_var(gd, pv_names[k]);
		pv_vx[k] = find_var_entry(gd, pv_names[k]);
		if (pv_id[k] < 0 || pv_vx[k] < 0) {
			vm_log("[native] scr_playersounds: off (no variable %s)", pv_names[k]);
			ok = false;
		}
	}
	for (int k = 0; k < PG_N; k++) {
		pg_id[k] = find_var_in(gd, pg_names[k], true);
		pg_vx[k] = -1;
		for (int i = 0; i < gd->nvars; i++)
			if (gd->vars[i].name && strcmp(gd->vars[i].name, pg_names[k]) == 0 && gd->vars[i].builtin < 0 &&
			    gd->vars[i].inst_type == -5) {
				pg_vx[k] = i;
				break;
			}
		if (pg_id[k] < 0 || pg_vx[k] < 0) {
			vm_log("[native] scr_playersounds: off (no global %s)", pg_names[k]);
			ok = false;
		}
	}
	int need[] = { PS.code, PS.f_play, PS.f_isp, PS.f_stop, PS.f_s3d, PS.f_setp, PS.f_getp, PS.f_setpaused, PS.f_getpaused,
	               PS.f_oneshot3d, PS.f_irandom, PS.f_tcheck, PS.s_state, PS.s_ground, PS.s_transfo, PS.s_detransfo,
	               PS.s_wbland, PS.vx_x, PS.vx_y, PS.vx_spr, PS.vx_ystart, N.f_iexists };
	for (size_t i = 0; i < sizeof need / sizeof need[0]; i++)
		if (need[i] < 0) {
			vm_log("[native] scr_playersounds: off (item %d not found)", (int)i);
			ok = false;
		}
	if (ok && data_find_object(gd, "obj_player") == 600 &&
	    (!getenv("PT_NATIVE_PSND") || atoi(getenv("PT_NATIVE_PSND")) != 0)) {
		native_fns[PS.code] = native_psnd;
		vm_log("[native] scr_playersounds: on");
	}
	if (ok && getenv("PT_PSND_FUZZ")) {
		psnd_rng = (uint32_t)atoi(getenv("PT_PSND_FUZZ"));
		psnd_fuzz_native = native_fns[PS.code] == native_psnd;
		psnd_fuzz_fn = find_func(gd, "gml_Script_scr_playersounds");
		if (psnd_fuzz_fn >= 0) {
			native_fns[PS.code] = psnd_fuzz;
			psnd_fuzz_on = 1;
			fprintf(stderr, "[psnd] fuzz test, seed %u, %s script\n", psnd_rng, psnd_fuzz_native ? "native" : "compiled");
		}
	}
}

/* ---- scr_draw_text_arr: the wobbling text of the granny boxes, tips and signs. The compiled
 * code draws it a letter at a time: string_char_at, Wave, floor, draw_text_color and
 * string_width for each, up to 9 ms a frame on the Vita with a full box. Here a text element
 * with that effect (argument 5 == 2) is drawn in one go (draw_text_wobble); every other
 * element goes to the compiled code by itself, in its turn. PT_NATIVE_TEXT=0: off. */
void draw_text_wobble(double x, double y, const char *text, double dy_odd, double dy_even, uint32_t color, double alpha);
bool bvar_get(VM *vm, GMObject *target, int b, int index, RValue *out);
static struct { int code, f_self, v_offset, g_outline, b_time; bool pass; } TX;

static bool native_textarr(VM *vm, int argc, RValue *args, RValue *ret)
{
	if (TX.pass) {   /* one element handed back, see below (texts nested in it come here again) */
		TX.pass = false;
		return false;
	}
	if (argc < 6 || argc > 7 || !a_is_number(args[0]) || !a_is_number(args[1]) || args[2].kind != VT_ARRAY ||
	    !a_is_number(args[3]) || !a_is_number(args[4]) || !a_is_number(args[5]) || a_to_real(A, args[5]) != 2)
		return false;
	RValue *outline = a_member(vm->global, TX.g_outline);
	if (!outline || a_to_bool(*outline))
		return false;
	double o = 1;
	if (argc > 6 && args[6].kind != VT_UNDEFINED) {
		RValue *p = args[6].kind == VT_OBJECT ? a_member(args[6].o, TX.v_offset) : NULL;
		if (p ? !a_is_number(*p) : !(a_is_number(args[6]) && a_to_real(A, args[6]) == -4))
			return false;
		if (p)
			o = a_to_real(A, *p);
	}
	GMArray *arr = args[2].a;
	for (int i = 0; i < arr->len; i++) {
		RValue e = arr->items[i];
		if (e.kind != VT_ARRAY || e.a->len < 4 || !a_is_number(e.a->items[0]) || !a_is_number(e.a->items[1]) ||
		    !a_is_number(e.a->items[2]))
			return false;
	}
	/* floor(Wave(-1, 1, 0.1, 0)) */
	RValue tv;
	bvar_get(vm, NULL, TX.b_time, -1, &tv);
	double dir = floor(-1 + 1.0 + sin((tv.r * 0.001 + 0.1 * 0) / 0.1 * 6.283185307179586) * 1.0);
	a_retain(args[2]);
	for (int i = 0; i < arr->len; i++) {
		GMArray *b = arr->items[i].a;
		if (a_to_real(A, b->items[2]) == 0 && b->items[3].kind == VT_STRING) {
			draw_text_wobble(a_to_real(A, args[0]) + a_to_real(A, b->items[0]), a_to_real(A, args[1]) + a_to_real(A, b->items[1]),
			                 b->items[3].s->text, dir * o, -dir * o, (uint32_t)rv_to_int(args[3]), a_to_real(A, args[4]));
			continue;
		}
		RValue argv[7];
		for (int k = 0; k < argc; k++)
			argv[k] = args[k];
		/* at an index of the same parity: an icon's wobble depends on it (the filler before an
		 * odd one is an element of no known type, which draws nothing) */
		GMArray *one = arr_new(i % 2 + 1);
		if (i % 2) {
			GMArray *none = arr_new(4);
			for (int k = 0; k < 4; k++)
				arr_set(none, k, a_real(k == 2 ? -1 : 0));
			arr_set(one, 0, rv_array(none));
		}
		a_retain(arr->items[i]);
		arr_set(one, i % 2, arr->items[i]);
		argv[2] = rv_array(one);
		TX.pass = true;
		drop(A->call(vm, TX.f_self, argc, argv));
		TX.pass = false;
		a_release(argv[2]);
	}
	a_release(args[2]);
	*ret = rv_undef();
	return true;
}

static void textarr_init(VM *vm)
{
	GameData *gd = vm->data;
	TX.code = data_find_code(gd, "gml_Script_scr_draw_text_arr");
	TX.f_self = find_func(gd, "gml_Script_scr_draw_text_arr");
	TX.v_offset = find_var(gd, "offset");
	TX.g_outline = find_var_in(gd, "tdp_text_try_outline", true);
	TX.b_time = bvar_lookup("current_time");
	if (TX.code < 0 || TX.f_self < 0 || TX.v_offset < 0 || TX.g_outline < 0 || TX.b_time < 0) {
		vm_log("[native] scr_draw_text_arr: off (%d %d %d %d %d)", TX.code, TX.f_self, TX.v_offset, TX.g_outline, TX.b_time);
		return;
	}
	if (getenv("PT_NATIVE_TEXT") && atoi(getenv("PT_NATIVE_TEXT")) == 0)
		return;
	native_fns[TX.code] = native_textarr;
	vm_log("[native] scr_draw_text_arr: on");
}

/* ---- scr_string_width(text): the width of a text of one or more lines. The script first looks
 * for line breaks to measure each line by itself, but it compares two characters at a time with
 * a single "\n", which only a text of one character can match; so it always ends up returning
 * string_width(text), after copying two characters at every position. Wrapping a long tutorial
 * text (scr_separate_text calls this for every word) froze the Vita for a second on entering
 * tower_2. (For the text "\n" itself the script never returns; that is left to it.)
 * PT_NATIVE_STRW=0: off; PT_STRW_CHECK=1: runs the script too and compares. */
static struct { int code, f_self, f_width; bool pass, check; long n, bad; } SW;

static bool native_strwidth(VM *vm, int argc, RValue *args, RValue *ret)
{
	if (SW.pass || argc < 1 || args[0].kind != VT_STRING || strcmp(args[0].s->text, "\n") == 0)
		return false;
	*ret = A->call(vm, SW.f_width, 1, args);
	if (SW.check) {
		SW.pass = true;
		RValue r = A->call(vm, SW.f_self, argc, args);
		SW.pass = false;
		SW.n++;
		if (r.kind != ret->kind || a_to_real(A, r) != a_to_real(A, *ret)) {
			SW.bad++;
			fprintf(stderr, "[strw] DIFFERENT: script %g, native %g: %s\n", a_to_real(A, r), a_to_real(A, *ret), args[0].s->text);
		}
		if (SW.n % 50 == 0 || SW.n < 5)
			fprintf(stderr, "[strw] %ld calls, %ld different\n", SW.n, SW.bad);
		a_release(r);
	}
	return true;
}

static void strwidth_init(VM *vm)
{
	GameData *gd = vm->data;
	SW.code = data_find_code(gd, "gml_Script_scr_string_width");
	SW.f_self = find_func(gd, "gml_Script_scr_string_width");
	SW.f_width = find_func(gd, "string_width");
	if (SW.code < 0 || SW.f_self < 0 || SW.f_width < 0) {
		vm_log("[native] scr_string_width: off (%d %d %d)", SW.code, SW.f_self, SW.f_width);
		return;
	}
	if (getenv("PT_NATIVE_STRW") && atoi(getenv("PT_NATIVE_STRW")) == 0)
		return;
	SW.check = getenv("PT_STRW_CHECK") != NULL;
	native_fns[SW.code] = native_strwidth;
	vm_log("[native] scr_string_width: on");
}

/* ---- scr_draw_granny_texture(x, y, xscale, yscale, tx, ty, background, bubble) and
 * scr_hub_bg_draw(x, y, gate sprite, frame, [alphafix]): a tiled picture in the shape of a
 * sprite, which the game builds on two surfaces; drawn in one pass here (draw_masked_tiles,
 * draw.c). Anything unusual goes to the compiled code. PT_NATIVE_TILES=0: off. */
bool draw_masked_ready(bool gui);
bool draw_box_visible(double x, double y, double w, double h);
bool draw_masked_fits(int shape, double xs, double ys);
void draw_masked_tiles(bool gui, int shape, double sub, double x, double y, double xs, double ys, int tiles, double tsub,
                       double tx, double ty);
void draw_sprite_ext_(int spr, double sub, double x, double y, double xs, double ys, double rot, uint32_t col, double alpha);
/* the one gate picture with half-transparent pixels (spr_gate_chateauBG's smoke): the surface
 * makes the gate itself show through there, so it keeps its surfaces */
#define GATE_BG_TRANSLUCENT 799
static struct { int granny, hub, v_alpha, v_pos, v_spr, v_plx; } TL;

static bool native_granny(VM *vm, int argc, RValue *args, RValue *ret)
{
	(void)vm;
	if (argc < 6 || argc > 8)
		return false;
	for (int i = 0; i < argc; i++)
		if (!a_is_number(args[i]) && !(i >= 6 && args[i].kind == VT_UNDEFINED))
			return false;
	int back = argc > 6 && args[6].kind != VT_UNDEFINED ? (int)a_to_real(A, args[6]) : 2838;
	int bubble = argc > 7 && args[7].kind != VT_UNDEFINED ? (int)a_to_real(A, args[7]) : 2420;
	double xs = a_to_real(A, args[2]), ys = a_to_real(A, args[3]);
	if (!draw_masked_fits(bubble, xs, ys) || !draw_masked_ready(true))
		return false;
	draw_masked_tiles(true, bubble, 0, a_to_real(A, args[0]), a_to_real(A, args[1]), xs, ys, back, 0,
	                  a_to_real(A, args[4]), a_to_real(A, args[5]));
	*ret = rv_undef();
	return true;
}

static bool native_hub_bg(VM *vm, int argc, RValue *args, RValue *ret)
{
	if (argc < 4 || argc > 5 || !vm->self || vm->self->type != OBJ_INSTANCE)
		return false;
	for (int i = 0; i < 4; i++)
		if (!a_is_number(args[i]))
			return false;
	RValue *al = a_member(vm->self, TL.v_alpha), *pos = a_member(vm->self, TL.v_pos), *bg = a_member(vm->self, TL.v_spr),
	       *plx = a_member(vm->self, TL.v_plx);
	if (!al || !pos || !bg || !plx || !a_is_number(*al) || pos->kind != VT_ARRAY || !a_is_number(*bg))
		return false;
	double alpha = a_to_real(A, *al);
	if (!(alpha < 1))   /* nothing but the gate itself */
		return false;
	int gate = (int)a_to_real(A, args[2]);
	GameData *gd = vm->data;
	if (gate < 0 || gate >= gd->nsprites)
		return false;
	double x = a_to_real(A, args[0]), y = a_to_real(A, args[1]), sub = a_to_real(A, args[3]);
	const Sprite *s = &gd->sprites[gate];
	Instance *in = (Instance *)vm->self;
	/* out of view: the game builds the picture all the same */
	if (in->image_xscale == 1 && in->image_yscale == 1 && in->image_angle == 0 &&
	    !draw_box_visible(x - s->origin_x, y - s->origin_y, s->width, s->height)) {
		*ret = rv_undef();
		return true;
	}
	if ((int)a_to_real(A, *bg) == GATE_BG_TRANSLUCENT || !draw_masked_ready(false))
		return false;
	bool parallax = a_to_bool(*plx);
	GMArray *p = pos->a;
	for (int i = 0; i < p->len; i++) {
		RValue e = p->items[i];
		if (parallax ? e.kind != VT_ARRAY || e.a->len < 2 || !a_is_number(e.a->items[0]) || !a_is_number(e.a->items[1])
		             : !a_is_number(e))
			return false;
	}
	for (int i = 0; i < p->len; i++) {
		RValue e = p->items[i];
		double tx = parallax ? a_to_real(A, e.a->items[0]) - x : a_to_real(A, e);
		double ty = parallax ? a_to_real(A, e.a->items[1]) + s->height - y : s->height;
		draw_masked_tiles(false, gate, sub, x - s->origin_x, y - s->origin_y, 1, 1, (int)a_to_real(A, *bg), i, tx, ty);
	}
	if (alpha > 0)
		draw_sprite_ext_(gate, sub, x, y, in->image_xscale, in->image_yscale, in->image_angle, in->image_blend, alpha);
	*ret = rv_undef();
	return true;
}

static void tiles_init(VM *vm)
{
	GameData *gd = vm->data;
	TL.granny = data_find_code(gd, "gml_Script_scr_draw_granny_texture");
	TL.hub = data_find_code(gd, "gml_Script_scr_hub_bg_draw");
	TL.v_alpha = find_var(gd, "bgalpha");
	TL.v_pos = find_var(gd, "bgspritepos");
	TL.v_spr = find_var(gd, "bgsprite");
	TL.v_plx = find_var(gd, "bg_useparallax");
	if (getenv("PT_NATIVE_TILES") && atoi(getenv("PT_NATIVE_TILES")) == 0)
		return;
	bool hub = TL.hub >= 0 && TL.v_alpha >= 0 && TL.v_pos >= 0 && TL.v_spr >= 0 && TL.v_plx >= 0;
	if (TL.granny >= 0)
		native_fns[TL.granny] = native_granny;
	if (hub)
		native_fns[TL.hub] = native_hub_bg;
	vm_log("[native] granny box: %s, gate pictures: %s", TL.granny >= 0 ? "on" : "off", hub ? "on" : "off");
}

/* ---- options menu: the entries that do nothing on the Vita are left out (the screen is always
 * full, 960x544 and synced; the texture filter only runs at a fractional scale, and the 960x540
 * picture is shown 1:1). add_option_*(menu, id, name, ...) makes the entry and its value as
 * usual; it is then taken off the menu's list. PC: only with PT_VITA_MENU=1, to test. */
static struct { int code[3], self[3], v_options; bool pass; } OM;

static bool native_add_option(VM *vm, int which, int argc, RValue *args, RValue *ret)
{
	static const char *const gone[] = { "option_window_mode", "option_resolution", "option_vsync", "option_texfilter" };
	if (OM.pass || argc < 3 || args[0].kind != VT_OBJECT || args[2].kind != VT_STRING)
		return false;
	bool hit = false;
	for (int i = 0; i < 4; i++)
		hit |= !strcmp(args[2].s->text, gone[i]);
	if (!hit)
		return false;
	RValue *list = a_member(args[0].o, OM.v_options);
	int before = list && list->kind == VT_ARRAY ? list->a->len : -1;
	OM.pass = true;
	*ret = A->call(vm, OM.self[which], argc, args);
	OM.pass = false;
	list = a_member(args[0].o, OM.v_options);
	if (before >= 0 && list && list->kind == VT_ARRAY && list->a->len == before + 1) {
		RValue last = list->a->items[before];
		list->a->items[before] = rv_undef();
		list->a->len = before;
		a_release(last);
	}
	return true;
}

static bool native_opt_press(VM *vm, int argc, RValue *args, RValue *ret) { return native_add_option(vm, 0, argc, args, ret); }
static bool native_opt_toggle(VM *vm, int argc, RValue *args, RValue *ret) { return native_add_option(vm, 1, argc, args, ret); }
static bool native_opt_multi(VM *vm, int argc, RValue *args, RValue *ret) { return native_add_option(vm, 2, argc, args, ret); }

static void options_init(VM *vm)
{
#ifndef __vita__
	if (!getenv("PT_VITA_MENU") || atoi(getenv("PT_VITA_MENU")) == 0)
		return;
#endif
	static const char *const names[3] = { "gml_Script_add_option_press", "gml_Script_add_option_toggle",
	                                      "gml_Script_add_option_multiple" };
	static const NativeFn fns[3] = { native_opt_press, native_opt_toggle, native_opt_multi };
	OM.v_options = find_var(vm->data, "options");
	for (int i = 0; i < 3; i++) {
		OM.code[i] = data_find_code(vm->data, names[i]);
		OM.self[i] = find_func(vm->data, names[i]);
		if (OM.v_options < 0 || OM.code[i] < 0 || OM.self[i] < 0) {
			vm_log("[native] options menu: off");
			return;
		}
	}
	for (int i = 0; i < 3; i++)
		native_fns[OM.code[i]] = fns[i];
	vm_log("[native] options menu: on");
}

void native_init(VM *vm)
{
	GameData *gd = vm->data;
	A = vm_aot_api();
	const char *e = getenv("PT_NATIVE");
	if (e && atoi(e) == 0)
		return;
	uint32_t h = aot_code_hash(gd);
	if (h != NATIVE_INPUT_CODE_HASH) {
		vm_log("[native] input: off (game bytecode %08x, written for %08x)", h, NATIVE_INPUT_CODE_HASH);
		return;
	}
	N.code_key = data_find_code(gd, "gml_Script_anon_tdp_input_key_gml_GlobalScript_tdp_input_classes_316_tdp_input_key_gml_GlobalScript_tdp_input_classes");
	N.code_act = data_find_code(gd, "gml_Script_anon_tdp_input_action_gml_GlobalScript_tdp_input_classes_1897_tdp_input_action_gml_GlobalScript_tdp_input_classes");
	N.f_kc = find_func(gd, "keyboard_check");
	N.f_kcp = find_func(gd, "keyboard_check_pressed");
	N.f_kcr = find_func(gd, "keyboard_check_released");
	N.f_gbc = find_func(gd, "gamepad_button_check");
	N.f_gbcp = find_func(gd, "gamepad_button_check_pressed");
	N.f_gbcr = find_func(gd, "gamepad_button_check_released");
	N.v_type = find_var(gd, "type");
	N.v_value = find_var(gd, "value");
	N.v_held = find_var(gd, "held");
	N.v_pressed = find_var(gd, "pressed");
	N.v_released = find_var(gd, "released");
	N.v_axis = find_var(gd, "axis_value");
	N.v_actions = find_var(gd, "actions");
	N.v_update = find_var(gd, "update");
	N.f_iexists = find_func(gd, "instance_exists");
	N.f_vgg = find_func(gd, "variable_global_get");
	N.f_axis = find_func(gd, "gamepad_axis_value");
	N.obj_assigner = data_find_object(gd, "obj_inputAssigner");
	N.v_pindex = find_var(gd, "player_index");
	N.v_pdevice = find_var(gd, "player_input_device");
	N.v_cdz = find_var(gd, "custom_deadzone");
	N.v_cdz_press = find_var(gd, "custom_deadzone_press");
	N.v_cdz_horiz = find_var(gd, "custom_deadzone_horizontal");
	N.v_cdz_vert = find_var(gd, "custom_deadzone_vertical");
	N.v_jdir = find_var(gd, "joystick_direction");
	N.v_stick = find_var(gd, "stickpressed");
	N.g_dz_press = find_var_in(gd, "input_controller_deadzone_press", true);
	N.g_dz_horiz = find_var_in(gd, "input_controller_deadzone_horizontal", true);
	N.g_dz_vert = find_var_in(gd, "input_controller_deadzone_vertical", true);
	N.owner_key = 33523388;
	N.owner_stick = 33786900;
	int need[] = { N.code_key, N.code_act, N.f_kc, N.f_kcp, N.f_kcr, N.f_gbc, N.f_gbcp, N.f_gbcr, N.v_type, N.v_value,
	               N.v_held, N.v_pressed, N.v_released, N.v_axis, N.v_actions, N.v_update, N.f_iexists, N.f_vgg, N.f_axis,
	               N.obj_assigner, N.v_pindex, N.v_pdevice, N.v_cdz, N.v_cdz_press, N.v_cdz_horiz, N.v_cdz_vert, N.v_jdir,
	               N.v_stick, N.g_dz_press, N.g_dz_horiz, N.g_dz_vert };
	for (size_t i = 0; i < sizeof need / sizeof need[0]; i++)
		if (need[i] < 0) {
			vm_log("[native] input: off (item %d not found)", (int)i);
			return;
		}
	native_n = gd->ncode;
	native_fns = calloc((size_t)native_n, sizeof *native_fns);
	native_fns[N.code_key] = native_key;
	native_fns[N.code_act] = native_action;
	vm_log("[native] input: on");
	N.direct_checks = !builtin_logging() && (!getenv("PT_NATIVE_CHECKS") || atoi(getenv("PT_NATIVE_CHECKS")) != 0);
	N.code_update = data_find_code(gd, "gml_Script_tdp_input_update");
	N.code_get = data_find_code(gd, "gml_Script_tdp_input_get");
	N.f_set_dz = find_func(gd, "gamepad_set_axis_deadzone");
	N.f_map_first = find_func(gd, "ds_map_find_first");
	N.f_map_size = find_func(gd, "ds_map_size");
	N.f_map_value = find_func(gd, "ds_map_find_value");
	N.f_map_next = find_func(gd, "ds_map_find_next");
	N.g_input_list = find_var_in(gd, "input_list", true);
	N.g_ctrl_dz = find_var_in(gd, "input_controller_deadzone", true);
	if (N.code_update >= 0 && N.code_get >= 0 && N.f_set_dz >= 0 && N.f_map_first >= 0 && N.f_map_size >= 0 &&
	    N.f_map_value >= 0 && N.f_map_next >= 0 && N.g_input_list >= 0 && N.g_ctrl_dz >= 0 &&
	    (!getenv("PT_NATIVE_INUPDATE") || atoi(getenv("PT_NATIVE_INUPDATE")) != 0)) {
		native_fns[N.code_update] = native_update;
		native_fns[N.code_get] = native_get;
		vm_log("[native] input update + get: on%s", N.direct_checks ? " (direct checks)" : "");
	} else {
		vm_log("[native] input update + get: off");
	}
	solid_init(vm);
	collide_init(vm);
	player_init(vm);
	scd_init(vm);
	psnd_init(vm);
	textarr_init(vm);
	strwidth_init(vm);
	tiles_init(vm);
	options_init(vm);
}
