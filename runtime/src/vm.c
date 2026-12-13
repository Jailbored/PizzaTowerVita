/* Bytecode 17 interpreter.
 *
 * The operand stack is byte-addressed like GameMaker's own VM: ints and bools
 * take 4 bytes, doubles and int64 8, variables and strings 16. The bytecode
 * relies on this (dup counts bytes), so the layout is kept exact. A tag per
 * 4-byte unit marks where 16-byte values start so dup can retain them.
 */
#include "aot_api.h"
#include "gm.h"
#include "prof.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { T_D = 0, T_F = 1, T_I = 2, T_L = 3, T_B = 4, T_V = 5, T_S = 6, T_E = 15 };

static int type_size(int t)
{
	switch (t) {
	case T_D: case T_L: return 8;
	case T_V: case T_S: return 16;
	default: return 4;
	}
}

static uint8_t *tags;   /* 1 where a 16-byte value starts, per 4-byte unit */

void vm_log(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
}

/* --------------------------------------------------------------- frames */

typedef struct Frame {
	int code;
	VarMap locals;
	RValue *args;
	int argc;           /* arguments passed (argument_count) */
	int nslots;         /* writable argument slots, at least the declared count */
	int ninit;          /* slots set so far (the rest read as undefined; see arg_slot) */
	struct Frame *parent;
} Frame;

/* A frame has at least 16 argument slots (argumentN may be written past the arguments
 * passed), but only the passed and declared ones are set when it starts; a write further
 * up sets the slots below it first. Saves filling and releasing 16 slots per call. */
static RValue *arg_slot(Frame *f, int which)
{
	if (!f || which < 0 || which >= f->nslots)
		return NULL;
	while (f->ninit <= which)
		f->args[f->ninit++] = rv_undef();
	return &f->args[which];
}

static Frame *cur_frame;

void vm_error(VM *vm, const char *fmt, ...)
{
	va_list ap;
	char buf[512];
	va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	const char *where = cur_frame ? vm->data->code[cur_frame->code].name : "?";
	fprintf(stderr, "[error] %s (in %s)\n", buf, where);
}

/* ---------------------------------------------------------------- stack */

static inline void push_raw(VM *vm, const void *p, int n)
{
	if (vm->sp + n > VM_STACK_BYTES) {
		vm_log("fatal: VM stack overflow");
		exit(1);
	}
	memcpy(vm->stack + vm->sp, p, n);
	memset(tags + vm->sp / 4, 0, n / 4);
	vm->sp += n;
}

static inline void push_i32(VM *vm, int32_t v) { push_raw(vm, &v, 4); }
static inline void push_i64(VM *vm, int64_t v) { push_raw(vm, &v, 8); }
static inline void push_f64(VM *vm, double v) { push_raw(vm, &v, 8); }

/* takes ownership */
static inline void push_rv(VM *vm, RValue v)
{
	push_raw(vm, &v, 16);
	tags[(vm->sp - 16) / 4] = 1;
}

static inline int32_t pop_i32(VM *vm)
{
	int32_t v;
	vm->sp -= 4;
	memcpy(&v, vm->stack + vm->sp, 4);
	return v;
}

static inline int64_t pop_i64(VM *vm)
{
	int64_t v;
	vm->sp -= 8;
	memcpy(&v, vm->stack + vm->sp, 8);
	return v;
}

static inline double pop_f64(VM *vm)
{
	double v;
	vm->sp -= 8;
	memcpy(&v, vm->stack + vm->sp, 8);
	return v;
}

/* gives ownership to the caller */
static inline RValue pop_rv(VM *vm)
{
	RValue v;
	vm->sp -= 16;
	memcpy(&v, vm->stack + vm->sp, 16);
	tags[vm->sp / 4] = 0;
	return v;
}

static RValue pop_typed(VM *vm, int t)
{
	switch (t) {
	case T_D: return rv_real(pop_f64(vm));
	case T_F: { float f; vm->sp -= 4; memcpy(&f, vm->stack + vm->sp, 4); return rv_real(f); }
	case T_I: case T_E: return rv_int(pop_i32(vm));
	case T_L: return rv_int64(pop_i64(vm));
	case T_B: return rv_bool(pop_i32(vm) != 0);
	default: return pop_rv(vm);
	}
}

/* takes ownership of v */
static void push_typed(VM *vm, int t, RValue v)
{
	switch (t) {
	case T_D: push_f64(vm, rv_to_real(v)); rv_release(v); break;
	case T_F: { float f = (float)rv_to_real(v); push_raw(vm, &f, 4); rv_release(v); break; }
	case T_I: case T_E: push_i32(vm, (int32_t)rv_to_int(v)); rv_release(v); break;
	case T_L: push_i64(vm, rv_to_int(v)); rv_release(v); break;
	case T_B: push_i32(vm, rv_to_bool(v)); rv_release(v); break;
	default: push_rv(vm, v); break;
	}
}

/* ----------------------------------------------------- variable helpers */

/* argument handling: per-VARI index, -1 = not an argument variable */
static int8_t *var_arg;   /* 0..15 argumentN, 16 = argument[], 17 = argument_count */

/* "f().x = 1" and "f().x": the interpreter and the compiled code (pt.code) release the value they
 * took off the stack before they use the object it gave, so an object nothing else holds would be
 * freed first (the options menu's entries, once native.c takes them off their list: a crash on the
 * console). Such an object is kept here until the next one comes. */
static GMObject *temp_target;

static void keep_temp_target(GMObject *o)
{
	GMObject *old = temp_target;
	o->refs++;
	temp_target = o;
	if (old)
		obj_release(old);
}

GMObject *vm_resolve_instance(VM *vm, RValue target)
{
	if (target.kind == VT_OBJECT) {
		if (target.o && target.o->refs == 1 && target.o->type != OBJ_INSTANCE)
			keep_temp_target(target.o);
		return target.o;
	}
	if (!rv_is_number(target))
		return NULL;
	int64_t id = rv_to_int(target);
	switch (id) {
	case -1: case -6: return vm->self;   /* -6 "builtin" scope is the current self */
	case -2: return vm->other;
	case -5: return vm->global;
	case -4: return NULL;
	}
	if (id >= 100000)
		return (GMObject *)inst_find(vm, (int32_t)id);
	if (id >= 0 && id < vm->data->nobjects) {
		/* first live, active instance of the object or a child, in instance order: the
		 * cached per-object list instead of a walk over every instance (obj_player1.x
		 * and the like run this many times a frame) */
		GMObject *const *list;
		int n = inst_view(vm, target, &list);
		for (int i = 0; i < n; i++) {
			Instance *in = (Instance *)list[i];
			if (!in->destroyed && in->active)
				return (GMObject *)in;
		}
	}
	return NULL;
}

/* writes the chain of running code entries, innermost first */
void vm_backtrace(VM *vm, char *out, size_t n)
{
	out[0] = 0;
	size_t len = 0;
	for (Frame *f = cur_frame; f && len + 2 < n; f = f->parent) {
		int k = snprintf(out + len, n - len, "%s%s", len ? " <- " : "", vm->data->code[f->code].name);
		if (k < 0)
			break;
		len += (size_t)k;
	}
}

int vm_current_code(void)
{
	return cur_frame ? cur_frame->code : -1;
}

GMObject *vm_statics_for(VM *vm, int code)
{
	CodeEntry *c = &vm->data->code[code];
	if (!c->statics)
		c->statics = struct_new();
	return c->statics;
}

static RValue get_arg(Frame *f, int which)
{
	if (which < 16)
		return (f && which < f->ninit) ? rv_copy(f->args[which]) : rv_undef();
	if (which == 16) {
		GMArray *a = arr_new(f ? f->argc : 0);
		for (int i = 0; f && i < f->argc; i++)
			arr_set(a, i, rv_copy(f->args[i]));
		return rv_array(a);
	}
	return rv_real(f ? f->argc : 0);
}

/* Reads a user variable from an object, following constructor statics. */
static RValue *lookup_member(GMObject *o, int id)
{
	while (o) {
		RValue *v = vm_map_get(&o->vars, id);
		if (v)
			return v;
		o = o->static_parent;
	}
	return NULL;
}

static GMObject *scope_target(VM *vm, int inst)
{
	switch (inst) {
	case -1: case -6: return vm->self;
	case -2: return vm->other;
	case -5: return vm->global;
	case -16: return cur_frame ? vm_statics_for(vm, cur_frame->code) : NULL;
	case -15: case -7: return NULL;   /* argument, local: what vm_resolve_instance gives */
	}
	return vm_resolve_instance(vm, rv_int(inst));
}

/* Returns a new reference. index < 0 means "not an array access". */
static RValue var_get(VM *vm, int vidx, GMObject *target, int inst, int64_t index)
{
	VarDef *v = &vm->data->vars[vidx];
	if (var_arg[vidx] >= 0) {
		if (var_arg[vidx] == 16 && index >= 0)
			return (cur_frame && index < cur_frame->ninit) ? rv_copy(cur_frame->args[index]) : rv_undef();
		RValue a = get_arg(cur_frame, var_arg[vidx]);
		if (index >= 0 && var_arg[vidx] < 16) {
			/* argumentN[i]: element of an array passed as an argument */
			RValue e = a.kind == VT_ARRAY ? rv_copy(arr_get(a.a, index)) : rv_undef();
			rv_release(a);
			return e;
		}
		return a;
	}
	if (inst == -7) {
		RValue *p = cur_frame ? vm_map_get(&cur_frame->locals, v->var_id) : NULL;
		if (!p)
			return rv_undef();
		if (index >= 0)
			return p->kind == VT_ARRAY ? rv_copy(arr_get(p->a, index)) : rv_undef();
		return rv_copy(*p);
	}
	if (v->builtin >= 0) {
		RValue out;
		if (bvar_get(vm, target, v->builtin, (int)index, &out))
			return out;
	}
	if (!target) {
		vm_error(vm, "read of %s on a missing instance", v->name);
		return rv_undef();
	}
	RValue *p = lookup_member(target, v->var_id);
	if (!p) {
		if (vm->trace)
			vm_error(vm, "variable %s not set", v->name);
		return rv_undef();
	}
	if (index >= 0)
		return p->kind == VT_ARRAY ? rv_copy(arr_get(p->a, index)) : rv_undef();
	return rv_copy(*p);
}

static VarMap *var_map_for(VM *vm, GMObject *target, int inst)
{
	if (inst == -7)
		return cur_frame ? &cur_frame->locals : NULL;
	return target ? &target->vars : NULL;
}

/* Takes ownership of val. */
static const char *trace_var;

static void var_set(VM *vm, int vidx, GMObject *target, int inst, int64_t index, RValue val)
{
	VarDef *v = &vm->data->vars[vidx];
	if (trace_var && strcmp(v->name, trace_var) == 0) {
		GMString *s = rv_to_string(val);
		fprintf(stderr, "[trace] frame %llu %s[%lld] = %s (in %s)\n", (unsigned long long)vm->frame,
			v->name, (long long)index, s->text, cur_frame ? vm->data->code[cur_frame->code].name : "?");
		rv_release(rv_strobj(s));
	}
	if (var_arg[vidx] >= 0) {
		int which = var_arg[vidx] == 16 ? (int)index : var_arg[vidx];
		if (var_arg[vidx] < 16 && index >= 0 && cur_frame && which < cur_frame->nslots) {
			RValue *slot = arg_slot(cur_frame, which);
			if (slot->kind != VT_ARRAY) {
				rv_release(*slot);
				*slot = rv_array(arr_new(0));
			}
			arr_set(slot->a, index, val);
			return;
		}
		RValue *slot = arg_slot(cur_frame, which);
		if (slot) {
			rv_release(*slot);
			*slot = val;
		} else {
			rv_release(val);
		}
		return;
	}
	if (inst != -7 && v->builtin >= 0) {
		if (bvar_set(vm, target, v->builtin, (int)index, val))
			return;
	}
	VarMap *m = var_map_for(vm, target, inst);
	if (!m) {
		vm_error(vm, "write of %s on a missing instance", v->name);
		rv_release(val);
		return;
	}
	if (index < 0) {
		vm_map_set(m, v->var_id, val);
		return;
	}
	RValue *slot = vm_map_get(m, v->var_id);
	if (!slot || slot->kind != VT_ARRAY) {
		GMArray *a = arr_new(0);
		a->owner = vm->array_owner;
		vm_map_set(m, v->var_id, rv_array(a));
		slot = vm_map_get(m, v->var_id);
	} else if (slot->a->refs > 1 && slot->a->owner != vm->array_owner) {
		/* copy on write: the array is shared with another owner */
		GMArray *src = slot->a, *a = arr_new(src->len);
		for (int i = 0; i < src->len; i++)
			arr_set(a, i, rv_copy(src->items[i]));
		a->owner = vm->array_owner;
		vm_map_set(m, v->var_id, rv_array(a));
		slot = vm_map_get(m, v->var_id);
	}
	arr_set(slot->a, index, val);
}

/* multi-dimensional access (push.v with vt 0x10 / 0x90): the sub-array at index */
static RValue var_get_sub(VM *vm, int vt, int vidx, GMObject *target, int inst, int64_t index)
{
	RValue cur = var_get(vm, vidx, target, inst, -1);
	if (vt == 0x90 && cur.kind != VT_ARRAY) {
		rv_release(cur);
		GMArray *a = arr_new(0);
		a->owner = vm->array_owner;
		var_set(vm, vidx, target, inst, -1, rv_array(a));
		cur = var_get(vm, vidx, target, inst, -1);
	}
	RValue sub = cur.kind == VT_ARRAY ? arr_get(cur.a, index) : rv_undef();
	if (vt == 0x90 && sub.kind != VT_ARRAY && cur.kind == VT_ARRAY) {
		arr_set(cur.a, index, rv_array(arr_new(0)));
		sub = arr_get(cur.a, index);
	}
	RValue r = rv_copy(sub);
	rv_release(cur);
	return r;
}

/* Pops the instance operand used by stacktop/array accesses. */
static GMObject *pop_instance(VM *vm, int *inst_out)
{
	int32_t inst = pop_i32(vm);
	*inst_out = inst;
	if (inst == -9) {
		RValue t = pop_rv(vm);
		GMObject *o = vm_resolve_instance(vm, t);
		*inst_out = 0;
		rv_release(t);
		return o;
	}
	if (inst == -7)
		return NULL;
	return scope_target(vm, inst);
}

/* ------------------------------------------------------------- arithmetic */

static int result_type(int a, int b)
{
	if (a == T_V || b == T_V || a == T_S || b == T_S)
		return T_V;
	if (a == T_D || b == T_D || a == T_F || b == T_F)
		return T_D;
	if (a == T_L || b == T_L)
		return T_L;
	return T_I;
}

static bool is_intish(RValue v)
{
	return v.kind == VT_INT32 || v.kind == VT_INT64 || v.kind == VT_BOOL;
}

static RValue arith(VM *vm, int op, RValue a, RValue b)
{
	if (op == 0x0C && a.kind == VT_STRING && b.kind == VT_STRING) {
		GMString *s = str_new(NULL, a.s->len + b.s->len);
		memcpy(s->text, a.s->text, a.s->len);
		memcpy(s->text + a.s->len, b.s->text, b.s->len);
		return rv_strobj(s);
	}
	if (op == 0x08 && a.kind == VT_STRING && rv_is_number(b)) {
		/* string * count repeats the string */
		int n = (int)rv_to_int(b);
		GMString *s = str_new(NULL, n > 0 ? a.s->len * n : 0);
		for (int i = 0; i < n; i++)
			memcpy(s->text + i * a.s->len, a.s->text, a.s->len);
		return rv_strobj(s);
	}
	if (!rv_is_number(a) && a.kind != VT_UNDEFINED && !(a.kind == VT_OBJECT && a.o && a.o->type == OBJ_INSTANCE)) {
		if (a.kind == VT_STRING || b.kind == VT_STRING)
			vm_error(vm, "arithmetic on %s and %s", rv_kind_name(a), rv_kind_name(b));
	}
	bool ints = is_intish(a) && is_intish(b);
	switch (op) {
	case 0x0E: return rv_int64(rv_to_int(a) & rv_to_int(b));
	case 0x0F: return rv_int64(rv_to_int(a) | rv_to_int(b));
	case 0x10: return rv_int64(rv_to_int(a) ^ rv_to_int(b));
	case 0x13: return rv_int64(rv_to_int(a) << rv_to_int(b));
	case 0x14: return rv_int64(rv_to_int(a) >> rv_to_int(b));
	}
	if (ints && op != 0x09) {
		int64_t x = rv_to_int(a), y = rv_to_int(b), r = 0;
		switch (op) {
		case 0x08: r = x * y; break;
		case 0x0A: r = y ? x / y : 0; break;   /* GML div (the "rem" opcode): truncating division */
		case 0x0B: r = y ? x % y : 0; break;   /* GML mod / % */
		case 0x0C: r = x + y; break;
		case 0x0D: r = x - y; break;
		}
		if (a.kind == VT_INT64 || b.kind == VT_INT64)
			return rv_int64(r);
		return rv_real((double)r);
	}
	double x = rv_to_real(a), y = rv_to_real(b), r = 0;
	switch (op) {
	case 0x08: r = x * y; break;
	case 0x09: r = x / y; break;
	/* the "rem" opcode is GML's div, not a remainder: the hamkuff chain has dis div 24
	 * links (with % it drew 0-23, changing as the pig moved), menus centre with div 2 */
	case 0x0A: r = y != 0 ? trunc(x / y) : 0; break;
	case 0x0B: r = y != 0 ? fmod(x, y) : 0; break;
	case 0x0C: r = x + y; break;
	case 0x0D: r = x - y; break;
	}
	return rv_real(r);
}

/* ------------------------------------------------------------ calls */

static RValue run(VM *vm, int code, int argc, RValue *args);
static RValue run_aot(VM *vm, int code_index, int argc, RValue *args);
static RValue run_inner(VM *vm, int code, int argc, RValue *args);

RValue vm_run_code(VM *vm, int code, GMObject *self, GMObject *other, int argc, RValue *args)
{
	if (code < 0 || code >= vm->data->ncode)
		return rv_undef();
	GMObject *os = vm->self, *oo = vm->other;
	vm->self = self;
	vm->other = other;
	RValue r = run(vm, code, argc, args);
	vm->self = os;
	vm->other = oo;
	return r;
}

/* Calls a function value (method, script index or builtin ref). Takes no ownership. */
RValue vm_call_method(VM *vm, RValue fn, GMObject *self, int argc, RValue *args)
{
	GameData *gd = vm->data;
	if (fn.kind == VT_OBJECT && fn.o && fn.o->type == OBJ_METHOD) {
		Method *m = (Method *)fn.o;
		GMObject *s = self;
		if (m->self.kind != VT_UNDEFINED)
			s = vm_resolve_instance(vm, m->self);
		if (m->is_builtin) {
			RValue ret = rv_undef();
			GMObject *os = vm->self;
			vm->self = s;
			builtin_call(vm, m->func, &ret, argc, args);
			vm->self = os;
			return ret;
		}
		return vm_run_code(vm, m->func, s, vm->self, argc, args);
	}
	if (rv_is_number(fn)) {
		int64_t idx = rv_to_int(fn);
		if (idx >= FUNCREF_BUILTIN_BASE) {
			int fi = (int)(idx - FUNCREF_BUILTIN_BASE);
			if (fi < gd->nfuncs) {
				FuncDef *f = &gd->funcs[fi];
				RValue ret = rv_undef();
				if (f->code >= 0)
					return vm_run_code(vm, f->code, self, vm->self, argc, args);
				GMObject *os = vm->self;
				vm->self = self;
				builtin_call(vm, f->builtin, &ret, argc, args);
				vm->self = os;
				return ret;
			}
		} else if (idx >= 0 && idx < gd->nscripts) {
			return vm_run_code(vm, gd->script_code[idx], self, vm->self, argc, args);
		}
	}
	vm_error(vm, "call of a non-function (%s)", rv_kind_name(fn));
	return rv_undef();
}

/* calls function fidx with borrowed arguments; returns its result */
/* per function: the builtin's C function (when calls may go to it directly: no profiling,
 * no PT_LOG_BUILTIN) or its code entry. Most calls from compiled code (~2000 a frame, ~85%
 * of them builtins) take this path, so it skips the FuncDef and builtin table lookups. */
typedef struct { BuiltinFn fn; int code, builtin; } CallEnt;
static CallEnt *call_tab;

static void call_tab_build(VM *vm)
{
	GameData *gd = vm->data;
	bool direct = !builtin_logging();
	call_tab = calloc((size_t)gd->nfuncs + 1, sizeof *call_tab);
	for (int i = 0; i < gd->nfuncs; i++) {
		const FuncDef *f = &gd->funcs[i];
		call_tab[i].code = f->code;
		call_tab[i].builtin = f->builtin;
		if (f->code < 0 && f->builtin >= 0 && direct) {
			const Builtin *b = builtin_get(f->builtin);
			call_tab[i].fn = b ? b->fn : NULL;
		}
	}
}

static RValue call_args(VM *vm, int fidx, int argc, RValue *argv)
{
	if (!call_tab)
		call_tab_build(vm);
	const CallEnt *e = &call_tab[fidx];
	if (e->code >= 0)
		return vm_run_code(vm, e->code, vm->self, vm->other, argc, argv);
	if (e->fn) {
		RValue r = rv_undef();
		if (!g_prof_on) {
			e->fn(vm, &r, argc, argv);
		} else {   /* as builtin_call */
			prof_enter(PROF_BUILTIN + e->builtin);
			e->fn(vm, &r, argc, argv);
			prof_leave();
		}
		return r;
	}
	FuncDef *f = &vm->data->funcs[fidx];
	RValue ret = rv_undef();
	if (f->code >= 0) {
		ret = vm_run_code(vm, f->code, vm->self, vm->other, argc, argv);
	} else if (f->builtin >= 0) {
		builtin_call(vm, f->builtin, &ret, argc, argv);
	} else {
		static uint8_t *warned;
		if (!warned)
			warned = calloc(vm->data->nfuncs, 1);
		if (!warned[fidx]) {
			warned[fidx] = 1;
			vm_log("[unimplemented] %s", f->name);
		}
		vm->unimplemented_hits++;
	}
	return ret;
}

static void call_func(VM *vm, int fidx, int argc)
{
	RValue argv_local[16];
	RValue *argv = argc <= 16 ? argv_local : malloc(argc * sizeof(RValue));
	for (int i = 0; i < argc; i++)
		argv[i] = pop_rv(vm);
	RValue ret = call_args(vm, fidx, argc, argv);
	for (int i = 0; i < argc; i++)
		rv_release(argv[i]);
	if (argv != argv_local)
		free(argv);
	push_rv(vm, ret);
}

/* ------------------------------------------------------------ main loop */

typedef struct {
	GMObject *self, *other;
	GMObject **targets;
	int n, i;
} Env;

static int32_t sext23(uint32_t w)
{
	int32_t off = w & 0x7fffff;
	if (off & 0x400000)
		off -= 0x800000;
	return off;
}

/* --------------------------------------------- compiled code (aot_api.h) */

static const AotFn *aot_fns;
static int aot_n;
static const uint8_t *aot_off;   /* per code entry: 1 = run it in the interpreter anyway */
static uint8_t *code_kind;       /* (below, run) */

static int64_t aot_llround(double d) { return (int64_t)llround(d); }
static double aot_fmod(double x, double y) { return fmod(x, y); }
static double aot_trunc(double x) { return trunc(x); }

/* string constants: one shared string per index (strings are never changed in place),
 * instead of a new copy on every push */
static RValue *aot_strs;

static RValue aot_str_const(VM *vm, int si)
{
	GameData *gd = vm->data;
	if (si < 0 || si >= gd->nstrings)
		return rv_str("");
	if (!aot_strs)
		aot_strs = calloc(gd->nstrings, sizeof(RValue));   /* kind 0 = VT_REAL: not made yet */
	RValue *s = &aot_strs[si];
	if (s->kind != VT_STRING)
		*s = rv_str(gd->strings[si]);
	return rv_copy(*s);
}

/* var_set's element store, on a variable slot the compiled code keeps itself */
static void aot_slot_set_index(VM *vm, RValue *slot, int64_t index, RValue val)
{
	if (slot->kind != VT_ARRAY) {
		GMArray *a = arr_new(0);
		a->owner = vm->array_owner;
		rv_release(*slot);
		*slot = rv_array(a);
	} else if (slot->a->refs > 1 && slot->a->owner != vm->array_owner) {
		/* copy on write: the array is shared with another owner */
		GMArray *src = slot->a, *a = arr_new(src->len);
		for (int i = 0; i < src->len; i++)
			arr_set(a, i, rv_copy(src->items[i]));
		a->owner = vm->array_owner;
		rv_release(*slot);
		*slot = rv_array(a);
	}
	arr_set(slot->a, index, val);
}

static RValue aot_callv(VM *vm, RValue fn, RValue selfv, int argc, RValue *argv)
{
	GMObject *s = vm_resolve_instance(vm, selfv);
	if (!s)
		s = vm->self;
	return vm_call_method(vm, fn, s, argc, argv);
}

/* the target lists of compiled with-blocks: most are one instance or a few, so they come
 * from a pool of small blocks instead of malloc / free each time */
enum { ENV_SMALL = 16, ENV_POOL = 64 };
static GMObject *env_arena[ENV_POOL][ENV_SMALL];
static int env_free_slots[ENV_POOL], env_nfree = -1;

static GMObject **env_buf_get(void)
{
	if (env_nfree < 0) {
		for (int i = 0; i < ENV_POOL; i++)
			env_free_slots[i] = ENV_POOL - 1 - i;
		env_nfree = ENV_POOL;
	}
	return env_nfree ? env_arena[env_free_slots[--env_nfree]] : NULL;
}

/* with (f()): the struct is held while the block runs (instances have the instance list) */
static void env_hold(GMObject **targets, int n)
{
	if (n == 1 && targets[0]->type != OBJ_INSTANCE)
		targets[0]->refs++;
}

static void env_drop(GMObject **targets, int n)
{
	if (n == 1 && targets[0]->type != OBJ_INSTANCE)
		obj_release(targets[0]);
}

static void env_buf_put(GMObject **p)   /* a pool block back, or a malloc'd list freed */
{
	if (!p)
		return;
	uintptr_t a = (uintptr_t)p, lo = (uintptr_t)env_arena[0], hi = (uintptr_t)env_arena[ENV_POOL];
	if (a >= lo && a < hi)
		env_free_slots[env_nfree++] = (int)((a - lo) / sizeof env_arena[0]);
	else
		free(p);
}

static bool aot_env_enter(VM *vm, AotEnv *e, RValue t)
{
	GMObject **buf = env_buf_get();
	GMObject **list = NULL;
	int n = inst_collect_buf(vm, t, buf, buf ? ENV_SMALL : 0, &list);
	if (list != buf)
		env_buf_put(buf);
	if (n == 0) {
		env_buf_put(list);
		return false;
	}
	e->self = vm->self;
	e->other = vm->other;
	e->targets = list;
	e->n = n;
	e->i = 0;
	env_hold(list, n);
	vm->other = vm->self;
	vm->self = list[0];
	return true;
}

static void aot_env_leave(VM *vm, AotEnv *e)
{
	vm->self = e->self;
	vm->other = e->other;
	env_drop(e->targets, e->n);
	env_buf_put(e->targets);
	e->targets = NULL;
}

static bool aot_env_next(VM *vm, AotEnv *e)
{
	while (++e->i < e->n) {
		GMObject *o = e->targets[e->i];
		if (o->type == OBJ_INSTANCE && ((Instance *)o)->destroyed)
			continue;
		vm->self = o;
		return true;
	}
	aot_env_leave(vm, e);
	return false;
}

static RValue aot_pushaf(RValue a, int64_t idx)
{
	return a.kind == VT_ARRAY ? rv_copy(arr_get(a.a, idx)) : rv_undef();
}

static void aot_popaf(RValue a, int64_t idx, RValue val)
{
	if (a.kind == VT_ARRAY)
		arr_set(a.a, idx, val);
	else
		rv_release(val);
}

static RValue aot_pushac(RValue a, int64_t idx)
{
	RValue sub = rv_undef();
	if (a.kind == VT_ARRAY) {
		sub = arr_get(a.a, idx);
		if (sub.kind != VT_ARRAY) {
			arr_set(a.a, idx, rv_array(arr_new(0)));
			sub = arr_get(a.a, idx);
		}
	}
	return rv_copy(sub);
}

static bool aot_static_done(VM *vm, int code) { return vm->data->code[code].static_done; }
static void aot_set_static_done(VM *vm, int code) { vm->data->code[code].static_done = true; }
static void aot_error(VM *vm, const char *msg) { vm_error(vm, "%s", msg); }

static const AotApi aot_api = {
	AOT_ABI_VERSION,
	rv_release_slow, rv_to_real_slow, rv_to_int_slow, aot_llround, aot_fmod, aot_trunc,
	aot_str_const, arith, rv_compare,
	var_get, var_set, var_get_sub, scope_target, vm_resolve_instance,
	call_args, aot_callv,
	aot_env_enter, aot_env_next, aot_env_leave,
	aot_pushaf, aot_popaf, aot_pushac, aot_static_done, aot_set_static_done, aot_error,
	aot_slot_set_index,
	inst_geo_moved,
};

/* for the PC sampler: the compiled code entry whose function starts nearest below pc */
typedef struct { uintptr_t a; int i; } AotAddr;
static int cmp_aot_addr(const void *x, const void *y)
{
	uintptr_t a = ((const AotAddr *)x)->a, b = ((const AotAddr *)y)->a;
	return a < b ? -1 : a > b;
}

const void *vm_aot_any_fn(void)
{
	for (int i = 0; aot_fns && i < aot_n; i++)
		if (aot_fns[i])
			return (const void *)aot_fns[i];
	return NULL;
}

int vm_aot_index_at(uintptr_t pc)
{
	static AotAddr *t;
	static int n;
	if (!t && aot_fns) {
		t = malloc(aot_n * sizeof *t);
		for (int i = 0; i < aot_n; i++)
			if (aot_fns[i])
				t[n++] = (AotAddr){ (uintptr_t)aot_fns[i], i };
		qsort(t, n, sizeof *t, cmp_aot_addr);
	}
	int lo = 0, hi = n - 1, best = -1;
	while (lo <= hi) {
		int mid = (lo + hi) / 2;
		if (t[mid].a <= pc) {
			best = t[mid].i;
			lo = mid + 1;
		} else {
			hi = mid - 1;
		}
	}
	return best;
}

void vm_aot_set(const AotFn *fns, int n, const uint8_t *off)
{
	if (fns && trace_var) {
		/* compiled code writes most variables directly, past var_set's trace */
		vm_log("[aot] PT_TRACE_VAR is set: compiled code not used");
		fns = NULL;
	}
	aot_fns = fns;
	aot_n = n;
	aot_off = off;
	if (code_kind) {   /* (run builds it again) */
		free(code_kind);
		code_kind = NULL;
	}
}

/* PT_CODE_COUNT=<file> (PC): counts calls per code entry and writes "index count" lines
 * there at exit; build_code.py puts the most-called code in the first Vita code parts */
static uint32_t *code_count;
static int code_count_n;
static const char *code_count_path;
static GameData *code_count_gd;   /* names for the dump (a third column) */

static void code_count_dump(void)
{
	FILE *f = fopen(code_count_path, "w");
	if (!f)
		return;
	for (int i = 0; i < code_count_n; i++)
		if (code_count[i])
			fprintf(f, "%d %u %s\n", i, (unsigned)code_count[i], code_count_gd->code[i].name);
	fclose(f);
}

/* native versions of a few hot game functions (native.c); they may decline a call */
typedef bool (*NativeFn)(VM *vm, int argc, RValue *args, RValue *ret);
extern NativeFn *native_fns;
extern int native_n;
void native_init(VM *vm);

const AotApi *vm_aot_api(void) { return &aot_api; }

/* per code entry: 1 = compiled, 2 = has a native version (either way); rebuilt when the
 * compiled code changes */
enum { CK_COMPILED = 1, CK_NATIVE = 2 };

static void code_kind_build(VM *vm)
{
	int n = vm->data->ncode;
	uint8_t *k = calloc((size_t)n + 1, 1);
	for (int i = 0; i < n; i++) {
		if (aot_fns && i < aot_n && aot_fns[i] && !(aot_off && aot_off[i]))
			k[i] |= CK_COMPILED;
		if (native_fns && i < native_n && native_fns[i])
			k[i] |= CK_NATIVE;
	}
	code_kind = k;
}

static inline RValue run_dispatch(VM *vm, int code_index, int argc, RValue *args, int kind)
{
	if (kind & CK_NATIVE) {
		RValue r;
		if (native_fns[code_index](vm, argc, args, &r))
			return r;
	}
	return (kind & CK_COMPILED) ? run_aot(vm, code_index, argc, args) : run_inner(vm, code_index, argc, args);
}

static RValue run(VM *vm, int code_index, int argc, RValue *args)
{
	if (!code_kind) {
		static int count_init;
		if (!count_init) {
			count_init = 1;
			native_init(vm);
			code_count_path = getenv("PT_CODE_COUNT");
			if (code_count_path && *code_count_path) {
				code_count_n = vm->data->ncode;
				code_count_gd = vm->data;
				code_count = calloc(code_count_n, sizeof(uint32_t));
				atexit(code_count_dump);
			}
		}
		code_kind_build(vm);
	}
	if (code_count && code_index < code_count_n)
		code_count[code_index]++;
	int kind = code_kind[code_index];
	if (!g_prof_on)
		return run_dispatch(vm, code_index, argc, args, kind);
	prof_enter(code_index);
	RValue r = run_dispatch(vm, code_index, argc, args, kind);
	prof_leave();
	return r;
}

/* A compiled code entry: the same frame as run_inner gives it (arguments copied, locals,
 * depth), without the interpreter's operand stack and with-blocks, and without run_inner's
 * large stack frame, which every call from compiled code paid for (about 3% of a frame) */
static RValue run_aot(VM *vm, int code_index, int argc, RValue *args)
{
	CodeEntry *ce = &vm->data->code[code_index];
	Frame frame;
	memset(&frame, 0, sizeof frame);
	frame.code = code_index;
	frame.parent = cur_frame;
	RValue argbuf[16];
	frame.argc = argc;
	frame.nslots = argc > 16 ? argc : 16;
	if (ce->args > frame.nslots)
		frame.nslots = ce->args;
	frame.args = frame.nslots <= 16 ? argbuf : malloc(frame.nslots * sizeof(RValue));
	frame.ninit = argc > ce->args ? argc : ce->args;
	for (int i = 0; i < frame.ninit; i++)
		frame.args[i] = i < argc ? rv_copy(args[i]) : rv_undef();
	cur_frame = &frame;
	RValue result = rv_undef();
	if (++vm->depth > 512)
		vm_error(vm, "call depth exceeded");
	else {
		int base_sp = vm->sp;
		result = aot_fns[code_index](vm, &aot_api);
		while (vm->sp > base_sp) {   /* (compiled code leaves nothing; as run_inner, in case) */
			if (vm->sp - 16 >= base_sp && tags[(vm->sp - 16) / 4])
				rv_release(pop_rv(vm));
			else
				vm->sp -= 4;
		}
	}
	if (frame.locals.cap)
		vm_map_free(&frame.locals);
	for (int i = 0; i < frame.ninit; i++)
		rv_release(frame.args[i]);
	if (frame.args != argbuf)
		free(frame.args);
	cur_frame = frame.parent;
	vm->depth--;
	return result;
}

static RValue run_inner(VM *vm, int code_index, int argc, RValue *args)
{
	GameData *gd = vm->data;
	CodeEntry *ce = &gd->code[code_index];
	Frame frame = {0};
	frame.code = code_index;
	frame.parent = cur_frame;
	/* arguments are owned by the caller; the frame keeps its own copies so
	 * that writes to argumentN stay local */
	RValue argbuf[16];
	frame.argc = argc;
	frame.nslots = argc > 16 ? argc : 16;
	if (ce->args > frame.nslots)
		frame.nslots = ce->args;
	frame.args = frame.nslots <= 16 ? argbuf : malloc(frame.nslots * sizeof(RValue));
	frame.ninit = argc > ce->args ? argc : ce->args;
	for (int i = 0; i < frame.ninit; i++)
		frame.args[i] = i < argc ? rv_copy(args[i]) : rv_undef();
	cur_frame = &frame;
	if (++vm->depth > 512) {
		vm_error(vm, "call depth exceeded");
		vm->depth--;
		cur_frame = frame.parent;
		return rv_undef();
	}

	int base_sp = vm->sp;
	Env envs[32];
	int nenv = 0;
	RValue result = rv_undef();
	const uint8_t *pc = ce->code;

	if (aot_fns && code_index < aot_n && aot_fns[code_index] && !(aot_off && aot_off[code_index])) {
		/* compiled: same frame, no operand stack */
		result = aot_fns[code_index](vm, &aot_api);
		goto done;
	}

	for (;;) {
		if (pc >= ce->end)
			break;
		uint32_t w;
		memcpy(&w, pc, 4);
		uint32_t op = w >> 24;
		int t1 = (w >> 16) & 0xf, t2 = (w >> 20) & 0xf;
		int16_t lo = (int16_t)(w & 0xffff);
		const uint8_t *next = pc + 4;

		switch (op) {
		case 0x07: { /* conv */
			RValue v = pop_typed(vm, t1);
			push_typed(vm, t2, v);
			break;
		}
		case 0x08: case 0x09: case 0x0A: case 0x0B: case 0x0C: case 0x0D:
		case 0x0E: case 0x0F: case 0x10: case 0x13: case 0x14: {
			RValue b = pop_typed(vm, t1);
			RValue a = pop_typed(vm, t2);
			RValue r = arith(vm, op, a, b);
			rv_release(a);
			rv_release(b);
			push_typed(vm, result_type(t1, t2), r);
			break;
		}
		case 0x11: { /* neg */
			RValue a = pop_typed(vm, t1);
			RValue r = a.kind == VT_INT64 ? rv_int64(-a.i64) : rv_real(-rv_to_real(a));
			rv_release(a);
			push_typed(vm, t1, r);
			break;
		}
		case 0x12: { /* not */
			RValue a = pop_typed(vm, t1);
			RValue r;
			if (t1 == T_B || a.kind == VT_BOOL || a.kind == VT_REAL)
				r = rv_bool(!rv_to_bool(a));
			else
				r = rv_int64(~rv_to_int(a));
			rv_release(a);
			push_typed(vm, t1, r);
			break;
		}
		case 0x15: { /* cmp */
			RValue b = pop_typed(vm, t1);
			RValue a = pop_typed(vm, t2);
			bool ok;
			int c = rv_compare(a, b, &ok);
			bool res = false;
			switch ((w >> 8) & 0xff) {
			case 1: res = ok && c < 0; break;
			case 2: res = ok && c <= 0; break;
			case 3: res = ok && c == 0; break;
			case 4: res = !(ok && c == 0); break;
			case 5: res = ok && c >= 0; break;
			case 6: res = ok && c > 0; break;
			}
			rv_release(a);
			rv_release(b);
			push_i32(vm, res);
			break;
		}
		case 0x45: { /* pop */
			uint32_t ref;
			memcpy(&ref, pc + 4, 4);
			next = pc + 8;
			int vidx = ref & 0x07ffffff;
			int vt = (ref >> 24) & 0xf8;
			int inst = lo;
			GMObject *target = NULL;
			int64_t index = -1;
			RValue val;
			if (vt == 0x00) {          /* array element */
				if (t1 == T_I) {
					val = pop_typed(vm, t2);
					index = pop_i32(vm);
					target = pop_instance(vm, &inst);
				} else {
					index = pop_i32(vm);
					target = pop_instance(vm, &inst);
					val = pop_typed(vm, t2);
				}
			} else if (vt == 0x80) {   /* stacktop */
				if (t1 == T_I) {
					val = pop_typed(vm, t2);
					target = pop_instance(vm, &inst);
				} else {
					target = pop_instance(vm, &inst);
					val = pop_typed(vm, t2);
				}
			} else if (inst == -9) {
				RValue t;
				if (t1 == T_I) {
					val = pop_typed(vm, t2);
					t = pop_rv(vm);
				} else {
					t = pop_rv(vm);
					val = pop_typed(vm, t2);
				}
				target = vm_resolve_instance(vm, t);
				rv_release(t);
				inst = 0;
			} else {
				val = pop_typed(vm, t2);
				target = scope_target(vm, inst);
			}
			var_set(vm, vidx, target, inst, index, val);
			break;
		}
		case 0x84: /* pushi */
			push_i32(vm, lo);
			break;
		case 0x86: { /* dup */
			int sz = type_size(t1);
			int extra = (w >> 8) & 0xff;
			if (extra & 0x80) {
				/* swap: move the block below the top n items above them */
				int top = (w & 0xff) * sz;
				int low = ((extra & 0x7f) >> 3) * sz;
				if (top && low) {
					uint8_t tmp[256], ttmp[64];
					int start = vm->sp - top - low;
					memcpy(tmp, vm->stack + start, low);
					memcpy(ttmp, tags + start / 4, low / 4);
					memmove(vm->stack + start, vm->stack + start + low, top);
					memmove(tags + start / 4, tags + (start + low) / 4, top / 4);
					memcpy(vm->stack + start + top, tmp, low);
					memcpy(tags + (start + top) / 4, ttmp, low / 4);
				}
			} else {
				int n = ((w & 0xff) + 1) * sz;
				int start = vm->sp - n;
				memcpy(vm->stack + vm->sp, vm->stack + start, n);
				memcpy(tags + vm->sp / 4, tags + start / 4, n / 4);
				for (int u = 0; u < n / 4; u++) {
					if (tags[start / 4 + u]) {
						RValue v;
						memcpy(&v, vm->stack + start + u * 4, 16);
						rv_retain(v);
					}
				}
				vm->sp += n;
			}
			break;
		}
		case 0x9C: /* ret */
			result = pop_typed(vm, t1);
			goto done;
		case 0x9D: /* exit */
			goto done;
		case 0x9E: /* popz */
			rv_release(pop_typed(vm, t1));
			break;
		case 0xB6: /* b */
			next = pc + sext23(w) * 4;
			break;
		case 0xB7: /* bt */
			if (pop_i32(vm))
				next = pc + sext23(w) * 4;
			break;
		case 0xB8: /* bf */
			if (!pop_i32(vm))
				next = pc + sext23(w) * 4;
			break;
		case 0xBA: { /* pushenv */
			int32_t inst = pop_i32(vm);
			RValue t = inst == -9 ? pop_rv(vm) : rv_int(inst);
			GMObject **list = NULL;
			int n = inst_collect(vm, t, &list);
			if (n && nenv < 32)
				env_hold(list, n);
			rv_release(t);
			if (n == 0 || nenv == 32) {
				free(list);
				if (nenv == 32)
					vm_error(vm, "with nesting too deep");
				next = pc + sext23(w) * 4 + 4;
				break;
			}
			Env *e = &envs[nenv++];
			e->self = vm->self;
			e->other = vm->other;
			e->targets = list;
			e->n = n;
			e->i = 0;
			vm->other = vm->self;
			vm->self = list[0];
			break;
		}
		case 0xBB: { /* popenv */
			if (nenv == 0)
				break;
			Env *e = &envs[nenv - 1];
			bool drop = (w & 0xffffff) == 0xf00000;
			if (!drop) {
				while (++e->i < e->n) {
					GMObject *o = e->targets[e->i];
					if (o->type == OBJ_INSTANCE && ((Instance *)o)->destroyed)
						continue;
					vm->self = o;
					next = pc + sext23(w) * 4;
					goto next_insn;
				}
			}
			vm->self = e->self;
			vm->other = e->other;
			env_drop(e->targets, e->n);
			free(e->targets);
			nenv--;
			break;
		}
		case 0xC0: case 0xC1: case 0xC2: case 0xC3: { /* push variants */
			switch (t1) {
			case T_D: { double d; memcpy(&d, pc + 4, 8); push_f64(vm, d); next = pc + 12; break; }
			case T_L: { int64_t l; memcpy(&l, pc + 4, 8); push_i64(vm, l); next = pc + 12; break; }
			case T_I: case T_B: case T_F: { push_raw(vm, pc + 4, 4); next = pc + 8; break; }
			case T_E: push_i32(vm, lo); break;
			case T_S: {
				uint32_t si;
				memcpy(&si, pc + 4, 4);
				next = pc + 8;
				push_rv(vm, rv_str(si < (uint32_t)gd->nstrings ? gd->strings[si] : ""));
				break;
			}
			case T_V: {
				uint32_t ref;
				memcpy(&ref, pc + 4, 4);
				next = pc + 8;
				int vidx = ref & 0x07ffffff;
				int vt = (ref >> 24) & 0xf8;
				int inst = lo;
				if (op == 0xC1) inst = -7;
				if (op == 0xC2) inst = -5;
				if (vt == 0x00 || vt == 0x10 || vt == 0x90) {
					int64_t index = pop_i32(vm);
					GMObject *target = pop_instance(vm, &inst);
					if (vt == 0x00)
						push_rv(vm, var_get(vm, vidx, target, inst, index));
					else
						push_rv(vm, var_get_sub(vm, vt, vidx, target, inst, index));
				} else if (vt == 0x80) {
					GMObject *target = pop_instance(vm, &inst);
					push_rv(vm, var_get(vm, vidx, target, inst, -1));
				} else if (inst == -9) {
					/* stacktop encoded in the instruction: the target is a value */
					RValue t = pop_rv(vm);
					GMObject *target = vm_resolve_instance(vm, t);
					rv_release(t);
					push_rv(vm, var_get(vm, vidx, target, 0, -1));
				} else {
					GMObject *target = inst == -7 ? NULL : scope_target(vm, inst);
					push_rv(vm, var_get(vm, vidx, target, inst, -1));
				}
				break;
			}
			}
			break;
		}
		case 0xD9: { /* call */
			uint32_t fidx;
			memcpy(&fidx, pc + 4, 4);
			next = pc + 8;
			call_func(vm, (int)fidx, w & 0xffff);
			break;
		}
		case 0x99: { /* callv */
			int n = w & 0xffff;
			RValue fn = pop_rv(vm);
			RValue selfv = pop_rv(vm);
			RValue argv_local[16];
			RValue *argv = n <= 16 ? argv_local : malloc(n * sizeof(RValue));
			for (int i = 0; i < n; i++)
				argv[i] = pop_rv(vm);
			GMObject *s = vm_resolve_instance(vm, selfv);
			if (!s)
				s = vm->self;
			RValue r = vm_call_method(vm, fn, s, n, argv);
			for (int i = 0; i < n; i++)
				rv_release(argv[i]);
			if (argv != argv_local)
				free(argv);
			rv_release(fn);
			rv_release(selfv);
			push_rv(vm, r);
			break;
		}
		case 0xFF: { /* extended ops */
			switch (lo) {
			case -1: /* chkindex */
				break;
			case -2: { /* pushaf */
				int64_t idx = pop_i32(vm);
				RValue a = pop_rv(vm);
				RValue r = a.kind == VT_ARRAY ? rv_copy(arr_get(a.a, idx)) : rv_undef();
				rv_release(a);
				push_rv(vm, r);
				break;
			}
			case -3: { /* popaf */
				int64_t idx = pop_i32(vm);
				RValue a = pop_rv(vm);
				RValue val = pop_rv(vm);
				if (a.kind == VT_ARRAY)
					arr_set(a.a, idx, val);
				else
					rv_release(val);
				rv_release(a);
				break;
			}
			case -4: { /* pushac */
				int64_t idx = pop_i32(vm);
				RValue a = pop_rv(vm);
				RValue sub = rv_undef();
				if (a.kind == VT_ARRAY) {
					sub = arr_get(a.a, idx);
					if (sub.kind != VT_ARRAY) {
						arr_set(a.a, idx, rv_array(arr_new(0)));
						sub = arr_get(a.a, idx);
					}
				}
				push_rv(vm, rv_copy(sub));
				rv_release(a);
				break;
			}
			case -5: /* setowner */
				vm->array_owner = pop_i32(vm);
				break;
			case -6: /* isstaticok */
				push_i32(vm, gd->code[code_index].static_done);
				break;
			case -7: /* setstatic */
				gd->code[code_index].static_done = true;
				break;
			case -8: case -9: /* savearef / restorearef: no stack effect here */
				break;
			case -10: { /* isnullish */
				RValue v;
				memcpy(&v, vm->stack + vm->sp - 16, 16);
				push_i32(vm, v.kind == VT_UNDEFINED || (v.kind == VT_PTR && !v.p));
				break;
			}
			default:
				vm_error(vm, "unknown extended op %d", lo);
				break;
			}
			break;
		}
		default:
			vm_error(vm, "unknown opcode %02x at +%x", op, (int)(pc - ce->code));
			goto done;
		}
next_insn:
		pc = next;
	}

done:
	while (nenv > 0) {
		Env *e = &envs[--nenv];
		vm->self = e->self;
		vm->other = e->other;
		env_drop(e->targets, e->n);
		free(e->targets);
	}
	/* drop anything the code left on the stack */
	while (vm->sp > base_sp) {
		if (vm->sp - 16 >= base_sp && tags[(vm->sp - 16) / 4])
			rv_release(pop_rv(vm));
		else
			vm->sp -= 4;
	}
	vm_map_free(&frame.locals);
	for (int i = 0; i < frame.ninit; i++)
		rv_release(frame.args[i]);
	if (frame.args != argbuf)
		free(frame.args);
	cur_frame = frame.parent;
	vm->depth--;
	return result;
}

/* ------------------------------------------------------------- setup */

VM *vm_new(GameData *gd)
{
	VM *vm = calloc(1, sizeof(VM));
	vm->data = gd;
	vm->stack = malloc(VM_STACK_BYTES + 64);
	tags = calloc(VM_STACK_BYTES / 4 + 16, 1);
	vm->global = struct_new();
	vm->next_id = 200000;
	vm->room = -1;
	vm->next_room = -1;
	vm->room_speed = 60;

	trace_var = getenv("PT_TRACE_VAR");
	var_arg = malloc(gd->nvars);
	for (int i = 0; i < gd->nvars; i++) {
		const char *n = gd->vars[i].name;
		var_arg[i] = -1;
		if (strncmp(n, "argument", 8) == 0) {
			if (n[8] == 0)
				var_arg[i] = 16;
			else if (strcmp(n + 8, "_count") == 0)
				var_arg[i] = 17;
			else if (n[8] >= '0' && n[8] <= '9')
				var_arg[i] = (int8_t)atoi(n + 8);
		}
	}
	return vm;
}
