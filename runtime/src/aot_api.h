/* Interface between the runtime and the game's scripts compiled to native code (AOT).
 *
 * ptconvert translates each bytecode code entry of the player's data.win into a C
 * function (aot_gen.c) and compiles them into a code file (codefile.c loads it). The
 * code file imports nothing: it reaches the runtime only through the AotApi table it is
 * handed on every call, and it keeps no writable data of its own (the Vita maps it
 * read-only). Its functions do exactly what the interpreter (vm.c) would do for the same
 * bytecode; the helpers below are inline copies of the runtime's value helpers, with the
 * rare cases going back to the runtime through the table.
 */
#ifndef AOT_API_H
#define AOT_API_H

#include "gm.h"

#define AOT_ABI_VERSION 4
#define AOT_MAGIC 0x50544f41u   /* "AOTP" */

typedef struct AotApi AotApi;
/* runs one code entry in the frame the interpreter has set up; returns its result */
typedef RValue (*AotFn)(VM *vm, const AotApi *A);

typedef struct AotEnv {
	GMObject *self, *other;
	GMObject **targets;
	int n, i;
} AotEnv;

struct AotApi {
	uint32_t abi;
	/* values */
	void (*release_slow)(RValue v);
	double (*to_real_slow)(RValue v);
	int64_t (*to_int_slow)(RValue v);
	int64_t (*llround_)(double d);
	double (*fmod_)(double x, double y);
	double (*trunc_)(double x);
	RValue (*str_const)(VM *vm, int string_index);
	RValue (*arith)(VM *vm, int op, RValue a, RValue b);   /* borrows a and b */
	int (*compare)(RValue a, RValue b, bool *ok);
	/* variables (vm.c's var_get / var_set; inst as in the bytecode, 0 = target given) */
	RValue (*var_get)(VM *vm, int vidx, GMObject *target, int inst, int64_t index);
	void (*var_set)(VM *vm, int vidx, GMObject *target, int inst, int64_t index, RValue val);
	RValue (*var_get_sub)(VM *vm, int vt, int vidx, GMObject *target, int inst, int64_t index);
	GMObject *(*scope_target)(VM *vm, int inst);
	GMObject *(*resolve)(VM *vm, RValue target);
	/* calls; the arguments are borrowed */
	RValue (*call)(VM *vm, int func_index, int argc, RValue *argv);
	RValue (*callv)(VM *vm, RValue fn, RValue selfv, int argc, RValue *argv);
	/* with: enter returns false when there is no instance to run the body for */
	bool (*env_enter)(VM *vm, AotEnv *e, RValue target);   /* borrows target */
	bool (*env_next)(VM *vm, AotEnv *e);                   /* true: run the body again */
	void (*env_leave)(VM *vm, AotEnv *e);
	/* extended ops */
	RValue (*pushaf)(RValue a, int64_t index);                     /* borrows a */
	void (*popaf)(RValue a, int64_t index, RValue val);            /* borrows a, takes val */
	RValue (*pushac)(RValue a, int64_t index);                     /* borrows a */
	bool (*static_done)(VM *vm, int code);
	void (*set_static_done)(VM *vm, int code);
	void (*error)(VM *vm, const char *msg);
	/* element store into a variable's slot, creating / copying the array like var_set */
	void (*slot_set_index)(VM *vm, RValue *slot, int64_t index, RValue val);
	/* x, y, scale, angle, sprite or mask written: queue the instance for the collision grid */
	void (*geo_moved)(Instance *in);
};

/* what a code file exports (symbol "pt_code_info") */
typedef struct AotInfo {
	uint32_t magic, abi;
	uint32_t datawin_size;     /* the data.win it was made from */
	uint32_t code_hash;        /* FNV-1a over that data.win's bytecode */
	uint32_t var_hash;         /* over the variable ids / builtin numbers it was made with */
	int ncode;                 /* code entries in that data.win */
	int nfns;                  /* functions in this file */
	const int32_t *idx;        /* the code entry of each, or NULL: fns[i] is entry i */
	const AotFn *fns;          /* NULL where an entry was not translated */
} AotInfo;
/* (the Vita's pt.code is split into parts that each fit one VM block, each part with its
 * own AotInfo listing the entries it holds) */

/* the Vita's pt.code: a list of ELF parts, each loaded into its own VM block */
#define AOT_PACK_MAGIC 0x50434f41u   /* "AOCP" */

uint32_t aot_code_hash(GameData *gd);
uint32_t aot_var_hash(GameData *gd);

#ifdef AOT_GENERATED
/* ------------------------------------------------ helpers for generated code */
#define AI static inline __attribute__((always_inline))
/* the larger helpers: inlined for speed, or (AOT_SMALL, the code the profile rarely or
 * never saw) one out-of-line copy per file, which roughly halves the code */
#ifdef AOT_SMALL
#define AB static __attribute__((noinline, unused))
#else
#define AB AI
#endif
#ifdef _WIN32
#define AOT_EXPORT __declspec(dllexport)
#define AOT_FN
#else
#define AOT_EXPORT __attribute__((visibility("default")))
#define AOT_FN __attribute__((visibility("hidden")))
#endif

AB void a_retain(RValue v)
{
	switch (v.kind) {
	case VT_STRING: if (v.s) v.s->refs++; break;
	case VT_ARRAY: if (v.a) v.a->refs++; break;
	case VT_OBJECT: if (v.o) v.o->refs++; break;
	}
}
#ifdef AOT_SMALL
AB void a_release_f(const AotApi *A, RValue v)
{
	if (v.kind == VT_STRING || v.kind == VT_ARRAY || v.kind == VT_OBJECT)
		A->release_slow(v);
}
#define a_release(v) a_release_f(A, (v))
#else
#define a_release(v) do { RValue a_r_ = (v); \
	if (a_r_.kind == VT_STRING || a_r_.kind == VT_ARRAY || a_r_.kind == VT_OBJECT) A->release_slow(a_r_); } while (0)
#endif

AI RValue a_real(double d) { RValue v; v.i64 = 0; v.r = d; v.flags = 0; v.kind = VT_REAL; return v; }
AI RValue a_int(int32_t i) { RValue v; v.i64 = 0; v.i32 = i; v.flags = 0; v.kind = VT_INT32; return v; }
AI RValue a_int64(int64_t i) { RValue v; v.i64 = i; v.flags = 0; v.kind = VT_INT64; return v; }
AI RValue a_bool(bool b) { RValue v; v.r = b ? 1.0 : 0.0; v.flags = 0; v.kind = VT_BOOL; return v; }
AI RValue a_undef(void) { RValue v; v.i64 = 0; v.flags = 0; v.kind = VT_UNDEFINED; return v; }
AI bool a_is_number(RValue v)
{
	return v.kind == VT_REAL || v.kind == VT_INT32 || v.kind == VT_INT64 || v.kind == VT_BOOL;
}
AB double a_to_real(const AotApi *A, RValue v)
{
	if (v.kind == VT_REAL || v.kind == VT_BOOL)
		return v.r;
	if (v.kind == VT_INT32)
		return v.i32;
	if (v.kind == VT_INT64)
		return (double)v.i64;
	return A->to_real_slow(v);
}
/* llround, exactly: d - (double)t is exact whenever d has a fractional part */
AB int64_t a_llround(const AotApi *A, double d)
{
	if (!(d > -9.0e18 && d < 9.0e18))
		return A->llround_(d);
	int64_t t = (int64_t)d;
	double f = d - (double)t;
	if (f >= 0.5)
		t++;
	else if (f <= -0.5)
		t--;
	return t;
}
AB int64_t a_to_int(const AotApi *A, RValue v)
{
	if (v.kind == VT_INT32)
		return v.i32;
	if (v.kind == VT_INT64)
		return v.i64;
	if (v.kind == VT_REAL || v.kind == VT_BOOL)
		return a_llround(A, v.r);
	return A->to_int_slow(v);
}
AB bool a_to_bool(RValue v)
{
	switch (v.kind) {
	case VT_INT32: return v.i32 > 0;
	case VT_INT64: return v.i64 > 0;
	case VT_REAL: case VT_BOOL: return v.r > 0.5;
	case VT_OBJECT: case VT_ARRAY: return true;
	case VT_PTR: return v.p != NULL;
	default: return false;
	}
}
AI double a_fabs(double x) { return x < 0 ? -x : x; }

/* Pure builtins called often from game code (round ~800 times a frame in Crust Cove's cave,
 * sign, array_length, abs...): the same results as builtins_core.c without the generic call
 * (argument array, call_args, builtin_call). A value that is not a plain number takes the
 * normal call, so conversions and errors stay the builtin's. */
AI int a_num_arg(RValue v, double *d)
{
	switch (v.kind) {
	case VT_REAL: case VT_BOOL: *d = v.r; return 1;
	case VT_INT32: *d = (double)v.i32; return 1;
	case VT_INT64: *d = (double)v.i64; return 1;
	default: return 0;
	}
}
/* gm_floor / gm_ceil / gm_nearbyint for |d| < 2^31 without libm (the console's code parts may
 * import nothing: copysign was an import); other values take the builtin */
AI double a_zero_like(double t, double v)
{
	union { double d; uint64_t u; } x = { v };
	return t == 0 ? ((x.u >> 63) ? -0.0 : 0.0) : t;
}
AI int a_round_arg(RValue v, double *d)
{
	return a_num_arg(v, d) && a_fabs(*d) < 2147483647.0;
}
AI RValue a_bi_round(VM *vm, const AotApi *A, uint32_t f, RValue *argv)
{
	double d;
	if (!a_round_arg(argv[0], &d))
		return A->call(vm, f, 1, argv);
	int i = (int)d;
	double t = (double)i, fr = d - t;
	if (fr > 0.5 || (fr == 0.5 && (i & 1)))
		t += 1;
	else if (fr < -0.5 || (fr == -0.5 && (i & 1)))
		t -= 1;
	return a_real(a_zero_like(t, d));
}
AI RValue a_bi_floor(VM *vm, const AotApi *A, uint32_t f, RValue *argv)
{
	double d;
	if (!a_round_arg(argv[0], &d))
		return A->call(vm, f, 1, argv);
	double t = (double)(int)d;
	if (t > d)
		t -= 1;
	return a_real(a_zero_like(t, d));
}
AI RValue a_bi_ceil(VM *vm, const AotApi *A, uint32_t f, RValue *argv)
{
	double d;
	if (!a_round_arg(argv[0], &d))
		return A->call(vm, f, 1, argv);
	double t = (double)(int)d;
	if (t < d)
		t += 1;
	return a_real(a_zero_like(t, d));
}
AI RValue a_bi_abs(VM *vm, const AotApi *A, uint32_t f, RValue *argv)
{
	double d;
	if (!a_num_arg(argv[0], &d))
		return A->call(vm, f, 1, argv);
	union { double d; uint64_t u; } x = { d };
	x.u &= ~(1ull << 63);   /* fabs, NaN included */
	return a_real(x.d);
}
AI RValue a_bi_sign(VM *vm, const AotApi *A, uint32_t f, RValue *argv)
{
	double d;
	return a_num_arg(argv[0], &d) ? a_real(d > 0 ? 1 : d < 0 ? -1 : 0) : A->call(vm, f, 1, argv);
}
AI RValue a_bi_array_length(VM *vm, const AotApi *A, uint32_t f, RValue *argv)
{
	(void)vm; (void)A; (void)f;
	return a_real(argv[0].kind == VT_ARRAY ? argv[0].a->len : 0);
}
AI RValue a_bi_is_array(VM *vm, const AotApi *A, uint32_t f, RValue *argv)
{
	(void)vm; (void)A; (void)f;
	return a_bool(argv[0].kind == VT_ARRAY);
}

/* value.c vm_map_get */
AB RValue *a_map_get(VarMap *m, int32_t key)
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
/* vm.c lookup_member: the variable on o or its constructor statics */
AB RValue *a_member(GMObject *o, int32_t key)
{
	while (o) {
		RValue *v = a_map_get(&o->vars, key);
		if (v)
			return v;
		o = o->static_parent;
	}
	return NULL;
}
#define A_INST(o) ((o) && (o)->type == OBJ_INSTANCE)

/* vm.c arith() for two numbers; anything else goes to the runtime */
AB RValue a_arith(VM *vm, const AotApi *A, int op, RValue a, RValue b)
{
	if (a.kind == VT_REAL && b.kind == VT_REAL) {
		double x = a.r, y = b.r;
		switch (op) {
		case 0x08: return a_real(x * y);
		case 0x09: return a_real(x / y);
		case 0x0C: return a_real(x + y);
		case 0x0D: return a_real(x - y);
		}
	} else if (a.kind == VT_INT32 && b.kind == VT_INT32) {
		int64_t x = a.i32, y = b.i32;
		switch (op) {
		case 0x08: return a_real((double)(x * y));
		case 0x09: return a_real((double)x / (double)y);
		case 0x0C: return a_real((double)(x + y));
		case 0x0D: return a_real((double)(x - y));
		}
	} else if ((a.kind == VT_REAL && b.kind == VT_INT32) || (a.kind == VT_INT32 && b.kind == VT_REAL)) {
		/* x + 32 and the like: real arithmetic, as vm.c does when either is not an integer */
		double x = a.kind == VT_REAL ? a.r : (double)a.i32, y = b.kind == VT_REAL ? b.r : (double)b.i32;
		switch (op) {
		case 0x08: return a_real(x * y);
		case 0x09: return a_real(x / y);
		case 0x0C: return a_real(x + y);
		case 0x0D: return a_real(x - y);
		}
	}
	return A->arith(vm, op, a, b);
}

#define GM_EPSILON_ 0.00001
/* rv_compare for numbers; anything else goes to the runtime */
AB int a_compare(const AotApi *A, RValue a, RValue b, bool *ok)
{
	if (a_is_number(a) && a_is_number(b)) {
		*ok = true;
		if ((a.kind == VT_INT64 || a.kind == VT_INT32) && (b.kind == VT_INT64 || b.kind == VT_INT32)) {
			int64_t x = a.kind == VT_INT32 ? a.i32 : a.i64, y = b.kind == VT_INT32 ? b.i32 : b.i64;
			return x < y ? -1 : x > y;
		}
		double x = a_to_real(A, a), y = a_to_real(A, b);
		if (a_fabs(x - y) <= GM_EPSILON_)
			return 0;
		return x < y ? -1 : 1;
	}
	return A->compare(a, b, ok);
}
#endif

#endif
