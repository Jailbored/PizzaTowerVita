/* AOT translator: turns each bytecode code entry of a data.win into a C function that
 * does what the interpreter (vm.c run_inner) does for it, so it can be compiled to
 * native code (see aot_api.h). Used by ptconvert on the player's PC; the output is made
 * from the player's own data.win and stays on their machine.
 *
 * The operand stack is resolved at translation time: the bytecode states the type of
 * every operand, so the shape of the stack (how many values, of which types) is known at
 * every instruction, and each stack position becomes a C local of the matching type.
 * Branch targets must agree on that shape, and instance operands that decide how much is
 * popped (-9 "value below") must be constants; a code entry that breaks either rule, or
 * uses anything else not handled here, is left to the interpreter.
 */
#include "aot_gen.h"
#include "aot_api.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { T_D = 0, T_F = 1, T_I = 2, T_L = 3, T_B = 4, T_V = 5, T_S = 6, T_E = 15 };

#define MAX_DEPTH 96
#define MAX_ENV 32
#define MAX_LOCALS 128

typedef struct {
	uint8_t t;          /* T_D, T_F, T_I (also bools and T_E), T_L, T_V (also strings) */
	bool hasc;          /* known 32-bit constant (pushi / push.e / push.i) */
	int32_t c;
} Ent;

typedef struct {
	int16_t n, nenv;
	Ent e[MAX_DEPTH];
} Shape;

static int norm_type(int t)
{
	switch (t) {
	case T_B: case T_E: case T_I: return T_I;
	case T_S: case T_V: return T_V;
	default: return t;
	}
}

static int type_size(int t)
{
	switch (t) {
	case T_D: case T_L: return 8;
	case T_V: case T_S: return 16;
	default: return 4;
	}
}

static const char *type_ch(int t)
{
	switch (t) {
	case T_D: return "d";
	case T_F: return "f";
	case T_I: return "i";
	case T_L: return "l";
	default: return "v";
	}
}

/* ------------------------------------------------------------ output buffer */

typedef struct {
	char *p;
	size_t n, cap;
} Buf;

static void bput(Buf *b, const char *fmt, ...)
{
	va_list ap;
	for (;;) {
		va_start(ap, fmt);
		size_t room = b->cap - b->n;
		int k = vsnprintf(b->p ? b->p + b->n : NULL, b->p ? room : 0, fmt, ap);
		va_end(ap);
		if (k < 0)
			return;
		if (b->p && (size_t)k < room) {
			b->n += (size_t)k;
			return;
		}
		size_t nc = b->cap ? b->cap * 2 : 65536;
		while (nc < b->n + (size_t)k + 1)
			nc *= 2;
		b->p = realloc(b->p, nc);
		b->cap = nc;
	}
}

/* ------------------------------------------------------------ translation */

typedef struct {
	GameData *gd;
	int code;
	const uint8_t *base;    /* start of the entry */
	const uint8_t *end;
	int ninsn;               /* words in [base, end) */
	Shape **shape;           /* per word offset: shape before the instruction, or NULL */
	uint8_t *label;          /* per word offset: branch target */
	uint8_t *declared;       /* [MAX_DEPTH][5]: locals used */
	const char *fail;
	int fail_at;
	Buf out;                 /* instructions being emitted */
	Buf fin;                 /* the finished function */
	/* local variables (inst -7) kept in C locals instead of the frame's map; off when the
	 * entry reaches them in a way only the map supports (then translated again) */
	bool c_locals, need_map_locals;
	int nlocals;
	int32_t local_ids[MAX_LOCALS];
} Tr;

/* per variable (VarDef index), worked out once per data.win */
typedef struct {
	int8_t arg;               /* vm.c var_arg: 0..15 argumentN, 16 argument[], 17 argument_count, -1 */
	int8_t field;             /* builtin instance field handled inline (BF_*), or 0 */
} VarInfo;
static VarInfo *g_vinfo;

/* builtin instance variables read / written as plain Instance fields (builtins_vars.c
 * bvar_get / bvar_set do nothing else for them) */
typedef struct {
	const char *name, *field;
	char kind;                /* 'd' double, 'i' int, 'b' bool, 'u' uint32 */
	bool settable;            /* the setter only stores the value */
} BField;
static const BField bfields[] = {
	{ NULL, NULL, 0, false },
	{ "x", "x", 'd', true }, { "y", "y", 'd', true },
	{ "xstart", "xstart", 'd', true }, { "ystart", "ystart", 'd', true },
	{ "xprevious", "xprevious", 'd', true }, { "yprevious", "yprevious", 'd', true },
	{ "hspeed", "hspeed", 'd', false }, { "vspeed", "vspeed", 'd', false },
	{ "speed", "speed", 'd', false }, { "direction", "direction", 'd', false },
	{ "friction", "friction", 'd', true }, { "gravity", "gravity", 'd', true },
	{ "gravity_direction", "gravity_direction", 'd', true },
	{ "image_index", "image_index", 'd', true }, { "image_speed", "image_speed", 'd', true },
	{ "image_xscale", "image_xscale", 'd', true }, { "image_yscale", "image_yscale", 'd', true },
	{ "image_angle", "image_angle", 'd', true }, { "image_alpha", "image_alpha", 'd', true },
	{ "depth", "depth", 'd', false },
	{ "sprite_index", "sprite_index", 'i', true }, { "mask_index", "mask_index", 'i', true },
	{ "image_blend", "image_blend", 'u', true },
	{ "id", "id", 'i', false }, { "object_index", "object_index", 'i', false }, { "layer", "layer", 'i', false },
	{ "visible", "visible", 'b', true }, { "persistent", "persistent", 'b', true }, { "solid", "solid", 'b', true },
};

static void vinfo_init(GameData *gd)
{
	g_vinfo = calloc(gd->nvars ? gd->nvars : 1, sizeof(VarInfo));
	for (int i = 0; i < gd->nvars; i++) {
		const char *n = gd->vars[i].name;
		VarInfo *vi = &g_vinfo[i];
		vi->arg = -1;
		if (strncmp(n, "argument", 8) == 0) {
			if (n[8] == 0)
				vi->arg = 16;
			else if (strcmp(n + 8, "_count") == 0)
				vi->arg = 17;
			else if (n[8] >= '0' && n[8] <= '9')
				vi->arg = (int8_t)atoi(n + 8);
		}
		if (gd->vars[i].builtin >= 0)
			for (int k = 1; k < (int)(sizeof bfields / sizeof bfields[0]); k++)
				if (gd->vars[i].builtin == bvar_lookup(bfields[k].name))
					vi->field = (int8_t)k;
	}
}

static void fail(Tr *tr, int at, const char *why)
{
	if (!tr->fail) {
		tr->fail = why;
		tr->fail_at = at;
	}
}

static int32_t sext23(uint32_t w)
{
	int32_t off = w & 0x7fffff;
	if (off & 0x400000)
		off -= 0x800000;
	return off;
}

static uint32_t word(Tr *tr, int at)
{
	uint32_t w;
	memcpy(&w, tr->base + at * 4, 4);
	return w;
}

/* length in words of the instruction at word offset 'at' */
static int insn_len(Tr *tr, int at)
{
	uint32_t w = word(tr, at);
	uint32_t op = w >> 24;
	int t1 = (w >> 16) & 0xf;
	switch (op) {
	case 0x45: case 0xD9: return 2;
	case 0xC0: case 0xC1: case 0xC2: case 0xC3:
		switch (t1) {
		case T_D: case T_L: return 3;
		case T_E: return 1;
		default: return 2;
		}
	}
	return 1;
}

static int slot_index(int t)
{
	switch (t) {
	case T_D: return 0;
	case T_F: return 1;
	case T_I: return 2;
	case T_L: return 3;
	default: return 4;
	}
}

static void use_slot(Tr *tr, int i, int t)
{
	tr->declared[i * 5 + slot_index(t)] = 1;
}

/* name of the C local for stack entry i of type t */
static const char *sv(int i, int t)
{
	static char buf[8][16];
	static int k;
	char *b = buf[k++ & 7];
	snprintf(b, 16, "%s%d", type_ch(t), i);
	return b;
}

/* An abstract stack being transformed by one instruction. pop/push only touch the
 * shape; the emitted C refers to the entries by index. */
typedef struct {
	Tr *tr;
	Shape s;
	int at;
} Cur;

static bool pop_ent(Cur *c, int want_t, Ent *out, int *idx)
{
	if (c->s.n <= 0) {
		fail(c->tr, c->at, "stack underflow");
		return false;
	}
	Ent e = c->s.e[c->s.n - 1];
	int wt = norm_type(want_t);
	if (wt != e.t) {
		fail(c->tr, c->at, "operand type differs from what was pushed");
		return false;
	}
	c->s.n--;
	*out = e;
	*idx = c->s.n;
	return true;
}

static int push_ent(Cur *c, int t, bool hasc, int32_t cval)
{
	if (c->s.n >= MAX_DEPTH) {
		fail(c->tr, c->at, "stack too deep");
		return 0;
	}
	int i = c->s.n++;
	c->s.e[i].t = (uint8_t)norm_type(t);
	c->s.e[i].hasc = hasc;
	c->s.e[i].c = cval;
	use_slot(c->tr, i, c->s.e[i].t);
	return i;
}

/* C expression for an entry popped as declared type t, as an RValue (pop_typed) */
static const char *as_rv(int idx, int t)
{
	static char buf[8][48];
	static int k;
	char *b = buf[k++ & 7];
	switch (t) {
	case T_D: snprintf(b, 48, "a_real(%s)", sv(idx, T_D)); break;
	case T_F: snprintf(b, 48, "a_real((double)%s)", sv(idx, T_F)); break;
	case T_I: case T_E: snprintf(b, 48, "a_int(%s)", sv(idx, T_I)); break;
	case T_L: snprintf(b, 48, "a_int64(%s)", sv(idx, T_L)); break;
	case T_B: snprintf(b, 48, "a_bool(%s != 0)", sv(idx, T_I)); break;
	default: snprintf(b, 48, "%s", sv(idx, T_V)); break;
	}
	return b;
}

/* emits: store RValue expression 'rv' (owned) into new entry idx as declared type t (push_typed) */
static void emit_store(Tr *tr, int idx, int t, const char *rv)
{
	Buf *o = &tr->out;
	switch (t) {
	case T_D: bput(o, "\t{ RValue t_ = %s; %s = a_to_real(A, t_); a_release(t_); }\n", rv, sv(idx, T_D)); break;
	case T_F: bput(o, "\t{ RValue t_ = %s; %s = (float)a_to_real(A, t_); a_release(t_); }\n", rv, sv(idx, T_F)); break;
	case T_I: case T_E:
		bput(o, "\t{ RValue t_ = %s; %s = (int32_t)a_to_int(A, t_); a_release(t_); }\n", rv, sv(idx, T_I));
		break;
	case T_L: bput(o, "\t{ RValue t_ = %s; %s = a_to_int(A, t_); a_release(t_); }\n", rv, sv(idx, T_L)); break;
	case T_B: bput(o, "\t{ RValue t_ = %s; %s = a_to_bool(t_); a_release(t_); }\n", rv, sv(idx, T_I)); break;
	default: bput(o, "\t%s = %s;\n", sv(idx, T_V), rv); break;
	}
}

/* entry type stored for a declared type */
static int store_type(int t) { return norm_type(t); }

static void emit_cleanup(Tr *tr, const Shape *s)
{
	for (int k = s->nenv - 1; k >= 0; k--)
		bput(&tr->out, "\tA->env_leave(vm, &envs[%d]);\n", k);
	for (int i = s->n - 1; i >= 0; i--)
		if (s->e[i].t == T_V)
			bput(&tr->out, "\ta_release(%s);\n", sv(i, T_V));
	if (tr->c_locals)
		for (int k = 0; k < tr->nlocals; k++)
			bput(&tr->out, "\ta_release(L%d);\n", k);
}

/* how the target of a variable access is known */
enum { IK_CONST, IK_RESOLVED, IK_DYN };
typedef struct {
	int kind;
	int c;        /* IK_CONST: the instance number */
} InstInfo;

/* emits code setting the C locals 'tgt' and 'inst' for a constant instance number */
static void emit_scope(Buf *o, int inst)
{
	switch (inst) {
	case -1: case -6: bput(o, "\ttgt = vm->self; inst = %d;\n", inst); break;
	case -2: bput(o, "\ttgt = vm->other; inst = %d;\n", inst); break;
	case -5: bput(o, "\ttgt = vm->global; inst = %d;\n", inst); break;
	case -7: bput(o, "\ttgt = NULL; inst = -7;\n"); break;
	case -15: bput(o, "\ttgt = NULL; inst = -15;\n"); break;   /* argument: scope_target gives NULL */
	default: bput(o, "\ttgt = A->scope_target(vm, %d); inst = %d;\n", inst, inst); break;
	}
}

/* pops the instance operand of an array / stacktop access (vm.c pop_instance) and emits
 * code setting 'tgt' and 'inst' */
static bool pop_instance(Cur *c, InstInfo *ii)
{
	Ent e;
	int idx;
	if (!pop_ent(c, T_I, &e, &idx))
		return false;
	Buf *o = &c->tr->out;
	if (e.hasc && e.c == -9) {
		Ent v;
		int vi;
		if (!pop_ent(c, T_V, &v, &vi))
			return false;
		bput(o, "\ttgt = A->resolve(vm, %s); a_release(%s); inst = 0;\n", sv(vi, T_V), sv(vi, T_V));
		ii->kind = IK_RESOLVED;
	} else if (e.hasc) {
		emit_scope(o, e.c);
		ii->kind = IK_CONST;
		ii->c = e.c;
	} else {
		/* a computed instance id; -9 would have needed a value below it, and -7 would
		 * mean the frame's locals */
		if (c->tr->c_locals)
			c->tr->need_map_locals = true;
		bput(o, "\tinst = %s; if (inst == -9) A->error(vm, \"aot: computed instance -9\");\n"
		        "\ttgt = inst == -7 ? NULL : A->scope_target(vm, inst);\n", sv(idx, T_I));
		ii->kind = IK_DYN;
	}
	return true;
}

static bool pop_i32(Cur *c, int *idx, Ent *e)
{
	return pop_ent(c, T_I, e, idx);
}

/* C local holding local variable 'id', or -1 when there is no room */
static int local_slot(Tr *tr, int32_t id)
{
	for (int k = 0; k < tr->nlocals; k++)
		if (tr->local_ids[k] == id)
			return k;
	if (tr->nlocals == MAX_LOCALS) {
		tr->need_map_locals = true;
		return -1;
	}
	tr->local_ids[tr->nlocals] = id;
	return tr->nlocals++;
}

/* Emits a variable read into stack entry r (vm.c var_get, with the common cases done
 * inline). 'idx' is the C expression of the array index, or NULL. */
static void emit_var_get(Cur *c, int r, int vidx, InstInfo ii, const char *idx)
{
	Tr *tr = c->tr;
	Buf *o = &tr->out;
	VarDef *v = &tr->gd->vars[vidx];
	VarInfo *vi = &g_vinfo[vidx];
	const char *dst = sv(r, T_V);
	const char *ix = idx ? idx : "-1";
	if (vi->arg >= 0 || ii.kind == IK_DYN) {
		bput(o, "\t%s = A->var_get(vm, %d, tgt, inst, %s);\n", dst, vidx, ix);
		return;
	}
	if (ii.kind == IK_CONST && ii.c == -7) {
		int k = tr->c_locals ? local_slot(tr, v->var_id) : -1;
		if (k < 0)
			bput(o, "\t%s = A->var_get(vm, %d, NULL, -7, %s);\n", dst, vidx, ix);
		else if (idx)
			bput(o, "\t%s = A->pushaf(L%d, %s);\n", dst, k, idx);
		else
			bput(o, "\t%s = L%d; a_retain(%s);\n", dst, k, dst);
		return;
	}
	if (v->builtin >= 0) {
		const BField *f = &bfields[vi->field];
		if (vi->field && !idx) {
			const char *conv = f->kind == 'b' ? "a_bool" : "a_real";
			bput(o, "\tif (A_INST(tgt)) %s = %s(((Instance *)tgt)->%s); else %s = A->var_get(vm, %d, tgt, inst, -1);\n",
			     dst, conv, f->field, dst, vidx);
		} else {
			bput(o, "\t%s = A->var_get(vm, %d, tgt, inst, %s);\n", dst, vidx, ix);
		}
		return;
	}
	/* a user variable on an instance or struct */
	if (idx)
		bput(o, "\t{ RValue *p_ = a_member(tgt, %d); if (p_ && p_->kind == VT_ARRAY) %s = A->pushaf(*p_, %s); "
		        "else %s = A->var_get(vm, %d, tgt, inst, %s); }\n", v->var_id, dst, idx, dst, vidx, idx);
	else
		bput(o, "\t{ RValue *p_ = a_member(tgt, %d); if (p_) { %s = *p_; a_retain(%s); } "
		        "else %s = A->var_get(vm, %d, tgt, inst, -1); }\n", v->var_id, dst, dst, dst, vidx);
}

/* Emits a variable store of the C RValue 'val_' (owned) (vm.c var_set, common cases inline) */
static void emit_var_set(Cur *c, int vidx, InstInfo ii, const char *idx)
{
	Tr *tr = c->tr;
	Buf *o = &tr->out;
	VarDef *v = &tr->gd->vars[vidx];
	VarInfo *vi = &g_vinfo[vidx];
	const char *ix = idx ? idx : "-1";
	if (vi->arg >= 0 || ii.kind == IK_DYN) {
		bput(o, "\tA->var_set(vm, %d, tgt, inst, %s, val_);\n", vidx, ix);
		return;
	}
	if (ii.kind == IK_CONST && ii.c == -7) {
		int k = tr->c_locals ? local_slot(tr, v->var_id) : -1;
		if (k < 0)
			bput(o, "\tA->var_set(vm, %d, NULL, -7, %s, val_);\n", vidx, ix);
		else if (idx)
			bput(o, "\tA->slot_set_index(vm, &L%d, %s, val_);\n", k, idx);
		else
			bput(o, "\ta_release(L%d); L%d = val_;\n", k, k);
		return;
	}
	if (v->builtin >= 0) {
		const BField *f = &bfields[vi->field];
		if (vi->field && f->settable && !idx) {
			const char *get = f->kind == 'd' ? "a_to_real(A, val_)" : f->kind == 'b' ? "a_to_bool(val_)" :
			                  f->kind == 'u' ? "(uint32_t)a_to_int(A, val_)" : "(int)a_to_int(A, val_)";
			static const char *geo[] = { "x", "y", "image_xscale", "image_yscale", "image_angle",
			                             "sprite_index", "mask_index" };
			bool g = false;
			for (int k = 0; k < (int)(sizeof geo / sizeof geo[0]); k++)
				g |= strcmp(f->field, geo[k]) == 0;
			if (g)   /* the collision grid must hear of it (inst_touch) */
				bput(o, "\tif (A_INST(tgt)) { Instance *i_ = (Instance *)tgt; i_->%s = %s; a_release(val_); "
				        "if (!i_->geo_queued) A->geo_moved(i_); } else A->var_set(vm, %d, tgt, inst, -1, val_);\n",
				     f->field, get, vidx);
			else
				bput(o, "\tif (A_INST(tgt)) { ((Instance *)tgt)->%s = %s; a_release(val_); } "
				        "else A->var_set(vm, %d, tgt, inst, -1, val_);\n", f->field, get, vidx);
		} else {
			bput(o, "\tA->var_set(vm, %d, tgt, inst, %s, val_);\n", vidx, ix);
		}
		return;
	}
	if (idx) {
		bput(o, "\tA->var_set(vm, %d, tgt, inst, %s, val_);\n", vidx, idx);
		return;
	}
	/* vm_map_set on the target's own variables when the variable is already there */
	bput(o, "\t{ RValue *p_ = tgt ? a_map_get(&tgt->vars, %d) : NULL; if (p_) { a_release(*p_); *p_ = val_; } "
	        "else A->var_set(vm, %d, tgt, inst, -1, val_); }\n", v->var_id, vidx);
}

static void emit_insn(Cur *c, int at, int len, int *succ, int *nsucc, bool *falls)
{
	Tr *tr = c->tr;
	Buf *o = &tr->out;
	uint32_t w = word(tr, at);
	uint32_t op = w >> 24;
	int t1 = (w >> 16) & 0xf, t2 = (w >> 20) & 0xf;
	int16_t lo = (int16_t)(w & 0xffff);
	*nsucc = 0;
	*falls = true;
	Ent a, b;
	int ai, bi;

	switch (op) {
	case 0x07: { /* conv */
		if (!pop_ent(c, t1, &a, &ai))
			return;
		const char *rv = as_rv(ai, t1);
		int r = push_ent(c, store_type(t2), false, 0);
		char tmp[64];
		snprintf(tmp, sizeof tmp, "%s", rv);
		emit_store(tr, r, t2, tmp);
		return;
	}
	case 0x08: case 0x09: case 0x0A: case 0x0B: case 0x0C: case 0x0D:
	case 0x0E: case 0x0F: case 0x10: case 0x13: case 0x14: {
		if (!pop_ent(c, t1, &b, &bi) || !pop_ent(c, t2, &a, &ai))
			return;
		char ea[64], eb[64];
		snprintf(eb, sizeof eb, "%s", as_rv(bi, t1));
		snprintf(ea, sizeof ea, "%s", as_rv(ai, t2));
		int rt;
		if (t1 == T_V || t2 == T_V || t1 == T_S || t2 == T_S) rt = T_V;
		else if (t1 == T_D || t2 == T_D || t1 == T_F || t2 == T_F) rt = T_D;
		else if (t1 == T_L || t2 == T_L) rt = T_L;
		else rt = T_I;
		bput(o, "\t{ RValue a_ = %s, b_ = %s; RValue r_ = a_arith(vm, A, 0x%02x, a_, b_); a_release(a_); a_release(b_);\n",
		     ea, eb, op);
		int r = push_ent(c, rt, false, 0);
		emit_store(tr, r, rt, "r_");
		bput(o, "\t}\n");
		return;
	}
	case 0x11: { /* neg */
		if (!pop_ent(c, t1, &a, &ai))
			return;
		bput(o, "\t{ RValue a_ = %s; RValue r_ = a_.kind == VT_INT64 ? a_int64(-a_.i64) : a_real(-a_to_real(A, a_)); a_release(a_);\n",
		     as_rv(ai, t1));
		int r = push_ent(c, t1, false, 0);
		emit_store(tr, r, t1, "r_");
		bput(o, "\t}\n");
		return;
	}
	case 0x12: { /* not */
		if (!pop_ent(c, t1, &a, &ai))
			return;
		bput(o, "\t{ RValue a_ = %s; RValue r_ = (%d || a_.kind == VT_BOOL || a_.kind == VT_REAL) ? a_bool(!a_to_bool(a_)) : a_int64(~a_to_int(A, a_)); a_release(a_);\n",
		     as_rv(ai, t1), t1 == T_B);
		int r = push_ent(c, t1, false, 0);
		emit_store(tr, r, t1, "r_");
		bput(o, "\t}\n");
		return;
	}
	case 0x15: { /* cmp */
		if (!pop_ent(c, t1, &b, &bi) || !pop_ent(c, t2, &a, &ai))
			return;
		char ea[64], eb[64];
		snprintf(eb, sizeof eb, "%s", as_rv(bi, t1));
		snprintf(ea, sizeof ea, "%s", as_rv(ai, t2));
		static const char *const tests[] = { "false", "ok_ && c_ < 0", "ok_ && c_ <= 0", "ok_ && c_ == 0",
		                                     "!(ok_ && c_ == 0)", "ok_ && c_ >= 0", "ok_ && c_ > 0" };
		int k = (w >> 8) & 0xff;
		int r = push_ent(c, T_I, false, 0);
		bput(o, "\t{ RValue a_ = %s, b_ = %s; bool ok_; int c_ = a_compare(A, a_, b_, &ok_); (void)c_; %s = %s; a_release(a_); a_release(b_); }\n",
		     ea, eb, sv(r, T_I), k >= 1 && k <= 6 ? tests[k] : "false");
		return;
	}
	case 0x45: { /* pop: variable store */
		uint32_t ref = word(tr, at + 1);
		int vidx = ref & 0x07ffffff;
		int vt = (ref >> 24) & 0xf8;
		int inst = lo;
		Ent v, ix;
		int vi, ii;
		InstInfo info = { IK_CONST, inst };
		bool has_idx = false;
		bput(o, "\t{ RValue val_; int64_t idx_ = -1; (void)idx_;\n");
		if (vt == 0x00) {
			has_idx = true;
			if (t1 == T_I) {
				if (!pop_ent(c, t2, &v, &vi)) return;
				bput(o, "\tval_ = %s;\n", as_rv(vi, t2));
				if (!pop_i32(c, &ii, &ix)) return;
				bput(o, "\tidx_ = %s;\n", sv(ii, T_I));
				if (!pop_instance(c, &info)) return;
			} else {
				if (!pop_i32(c, &ii, &ix)) return;
				bput(o, "\tidx_ = %s;\n", sv(ii, T_I));
				if (!pop_instance(c, &info)) return;
				if (!pop_ent(c, t2, &v, &vi)) return;
				bput(o, "\tval_ = %s;\n", as_rv(vi, t2));
			}
		} else if (vt == 0x80) {
			if (t1 == T_I) {
				if (!pop_ent(c, t2, &v, &vi)) return;
				bput(o, "\tval_ = %s;\n", as_rv(vi, t2));
				if (!pop_instance(c, &info)) return;
			} else {
				if (!pop_instance(c, &info)) return;
				if (!pop_ent(c, t2, &v, &vi)) return;
				bput(o, "\tval_ = %s;\n", as_rv(vi, t2));
			}
		} else if (inst == -9) {
			Ent t;
			int ti;
			if (t1 == T_I) {
				if (!pop_ent(c, t2, &v, &vi)) return;
				bput(o, "\tval_ = %s;\n", as_rv(vi, t2));
				if (!pop_ent(c, T_V, &t, &ti)) return;
			} else {
				if (!pop_ent(c, T_V, &t, &ti)) return;
				if (!pop_ent(c, t2, &v, &vi)) return;
				bput(o, "\tval_ = %s;\n", as_rv(vi, t2));
			}
			bput(o, "\ttgt = A->resolve(vm, %s); a_release(%s); inst = 0;\n", sv(ti, T_V), sv(ti, T_V));
			info.kind = IK_RESOLVED;
		} else {
			if (!pop_ent(c, t2, &v, &vi)) return;
			bput(o, "\tval_ = %s;\n", as_rv(vi, t2));
			emit_scope(o, inst);
		}
		emit_var_set(c, vidx, info, has_idx ? "idx_" : NULL);
		bput(o, "\t}\n");
		return;
	}
	case 0x84: { /* pushi */
		int r = push_ent(c, T_I, true, lo);
		bput(o, "\t%s = %d;\n", sv(r, T_I), lo);
		return;
	}
	case 0x86: { /* dup */
		int sz = type_size(t1);
		int extra = (w >> 8) & 0xff;
		if (extra & 0x80) {
			/* swap: the block of 'low' bytes below the top 'top' bytes moves above them */
			int top = (w & 0xff) * sz;
			int low = ((extra & 0x7f) >> 3) * sz;
			if (!top || !low)
				return;
			int i = c->s.n, acc = 0;
			while (i > 0 && acc < top)
				acc += type_size(c->s.e[--i].t);
			int top_start = i;
			if (acc != top) { fail(tr, at, "dup swap splits a value"); return; }
			acc = 0;
			while (i > 0 && acc < low)
				acc += type_size(c->s.e[--i].t);
			int low_start = i;
			if (acc != low) { fail(tr, at, "dup swap splits a value"); return; }
			/* new order: [top block][low block], moving through temporaries */
			Ent tmp[MAX_DEPTH];
			int nt = 0, n = c->s.n;
			bput(o, "\t{\n");
			for (int k = top_start; k < n; k++) {
				tmp[nt++] = c->s.e[k];
				bput(o, "\t%s tA%d = %s;\n", c->s.e[k].t == T_V ? "RValue" : c->s.e[k].t == T_D ? "double" :
				     c->s.e[k].t == T_F ? "float" : c->s.e[k].t == T_L ? "int64_t" : "int32_t", k, sv(k, c->s.e[k].t));
			}
			for (int k = low_start; k < top_start; k++) {
				tmp[nt++] = c->s.e[k];
				bput(o, "\t%s tB%d = %s;\n", c->s.e[k].t == T_V ? "RValue" : c->s.e[k].t == T_D ? "double" :
				     c->s.e[k].t == T_F ? "float" : c->s.e[k].t == T_L ? "int64_t" : "int32_t", k, sv(k, c->s.e[k].t));
			}
			int pos = low_start;
			for (int k = top_start; k < n; k++, pos++) {
				use_slot(tr, pos, c->s.e[k].t);
				bput(o, "\t%s = tA%d;\n", sv(pos, c->s.e[k].t), k);
			}
			for (int k = low_start; k < top_start; k++, pos++) {
				use_slot(tr, pos, c->s.e[k].t);
				bput(o, "\t%s = tB%d;\n", sv(pos, c->s.e[k].t), k);
			}
			bput(o, "\t}\n");
			memcpy(&c->s.e[low_start], tmp, nt * sizeof(Ent));
			return;
		}
		int n = ((w & 0xff) + 1) * sz;
		int i = c->s.n, acc = 0;
		while (i > 0 && acc < n)
			acc += type_size(c->s.e[--i].t);
		if (acc != n) { fail(tr, at, "dup splits a value"); return; }
		int top = c->s.n;
		for (int k = i; k < top; k++) {
			Ent e = c->s.e[k];
			int r = push_ent(c, e.t, e.hasc, e.c);
			if (e.t == T_V)
				bput(o, "\t%s = %s; a_retain(%s);\n", sv(r, T_V), sv(k, T_V), sv(r, T_V));
			else
				bput(o, "\t%s = %s;\n", sv(r, e.t), sv(k, e.t));
		}
		return;
	}
	case 0x9C: { /* ret */
		if (!pop_ent(c, t1, &a, &ai))
			return;
		bput(o, "\t{ RValue res_ = %s;\n", as_rv(ai, t1));
		emit_cleanup(tr, &c->s);
		bput(o, "\treturn res_; }\n");
		*falls = false;
		return;
	}
	case 0x9D: /* exit */
		emit_cleanup(tr, &c->s);
		bput(o, "\treturn a_undef();\n");
		*falls = false;
		return;
	case 0x9E: /* popz */
		if (!pop_ent(c, t1, &a, &ai))
			return;
		if (norm_type(t1) == T_V)
			bput(o, "\ta_release(%s);\n", sv(ai, T_V));
		return;
	case 0xB6: /* b */
		succ[(*nsucc)++] = at + sext23(w);
		bput(o, "\tgoto L%d;\n", at + sext23(w));
		*falls = false;
		return;
	case 0xB7: case 0xB8: /* bt, bf */
		if (!pop_i32(c, &ai, &a))
			return;
		succ[(*nsucc)++] = at + sext23(w);
		bput(o, "\tif (%s%s) goto L%d;\n", op == 0xB8 ? "!" : "", sv(ai, T_I), at + sext23(w));
		return;
	case 0xBA: { /* pushenv */
		if (!pop_i32(c, &ai, &a))
			return;
		if (c->s.nenv >= MAX_ENV) { fail(tr, at, "with nesting too deep"); return; }
		int k = c->s.nenv;
		int skip = at + sext23(w) + 1;
		if (a.hasc && a.c == -9) {
			Ent t;
			int ti;
			if (!pop_ent(c, T_V, &t, &ti)) return;
			bput(o, "\t{ bool in_ = A->env_enter(vm, &envs[%d], %s); a_release(%s); if (!in_) goto L%d; }\n",
			     k, sv(ti, T_V), sv(ti, T_V), skip);
		} else {
			if (!a.hasc)
				bput(o, "\tif (%s == -9) A->error(vm, \"aot: computed with target -9\");\n", sv(ai, T_I));
			bput(o, "\tif (!A->env_enter(vm, &envs[%d], a_int(%s))) goto L%d;\n", k, sv(ai, T_I), skip);
		}
		/* the skip target sees the stack without the env */
		succ[(*nsucc)++] = skip;
		c->s.nenv++;
		return;
	}
	case 0xBB: { /* popenv */
		if (c->s.nenv == 0)
			return;   /* the interpreter ignores it too */
		int k = c->s.nenv - 1;
		bool drop = (w & 0xffffff) == 0xf00000;
		if (drop) {
			bput(o, "\tA->env_leave(vm, &envs[%d]);\n", k);
		} else {
			bput(o, "\tif (A->env_next(vm, &envs[%d])) goto L%d;\n", k, at + sext23(w));
			succ[(*nsucc)++] = at + sext23(w);
		}
		c->s.nenv--;
		return;
	}
	case 0xC0: case 0xC1: case 0xC2: case 0xC3: { /* push */
		switch (t1) {
		case T_D: {
			double d;
			memcpy(&d, tr->base + (at + 1) * 4, 8);
			int r = push_ent(c, T_D, false, 0);
			uint64_t bits;
			memcpy(&bits, &d, 8);
			bput(o, "\t{ union { uint64_t u; double d; } k_ = { 0x%016llxull }; %s = k_.d; }\n",
			     (unsigned long long)bits, sv(r, T_D));
			return;
		}
		case T_L: {
			int64_t l;
			memcpy(&l, tr->base + (at + 1) * 4, 8);
			int r = push_ent(c, T_L, false, 0);
			bput(o, "\t%s = (int64_t)0x%016llxull;\n", sv(r, T_L), (unsigned long long)l);
			return;
		}
		case T_I: case T_B: {
			int32_t v;
			memcpy(&v, tr->base + (at + 1) * 4, 4);
			int r = push_ent(c, T_I, true, v);
			bput(o, "\t%s = %d;\n", sv(r, T_I), v);
			return;
		}
		case T_F: {
			uint32_t bits;
			memcpy(&bits, tr->base + (at + 1) * 4, 4);
			int r = push_ent(c, T_F, false, 0);
			bput(o, "\t{ union { uint32_t u; float f; } k_ = { 0x%08xu }; %s = k_.f; }\n", bits, sv(r, T_F));
			return;
		}
		case T_E: {
			int r = push_ent(c, T_I, true, lo);
			bput(o, "\t%s = %d;\n", sv(r, T_I), lo);
			return;
		}
		case T_S: {
			uint32_t si = word(tr, at + 1);
			int r = push_ent(c, T_V, false, 0);
			bput(o, "\t%s = A->str_const(vm, %u);\n", sv(r, T_V), si);
			return;
		}
		case T_V: {
			uint32_t ref = word(tr, at + 1);
			int vidx = ref & 0x07ffffff;
			int vt = (ref >> 24) & 0xf8;
			int inst = lo;
			if (op == 0xC1) inst = -7;
			if (op == 0xC2) inst = -5;
			Ent ix;
			int ii;
			InstInfo info = { IK_CONST, inst };
			if (vt == 0x00 || vt == 0x10 || vt == 0x90) {
				if (!pop_i32(c, &ii, &ix)) return;
				bput(o, "\t{ int64_t idx_ = %s;\n", sv(ii, T_I));
				if (!pop_instance(c, &info)) return;
				int r = push_ent(c, T_V, false, 0);
				if (vt == 0x00) {
					emit_var_get(c, r, vidx, info, "idx_");
				} else {
					/* multi-dimensional: through the runtime, which reaches locals in the map */
					if (tr->c_locals && !(info.kind == IK_CONST && info.c != -7))
						tr->need_map_locals = true;
					bput(o, "\t%s = A->var_get_sub(vm, 0x%x, %d, tgt, inst, idx_);\n", sv(r, T_V), vt, vidx);
				}
				bput(o, "\t}\n");
			} else if (vt == 0x80) {
				if (!pop_instance(c, &info)) return;
				int r = push_ent(c, T_V, false, 0);
				emit_var_get(c, r, vidx, info, NULL);
			} else if (inst == -9) {
				Ent t;
				int ti;
				if (!pop_ent(c, T_V, &t, &ti)) return;
				int r = push_ent(c, T_V, false, 0);
				bput(o, "\ttgt = A->resolve(vm, %s); a_release(%s); inst = 0;\n", sv(ti, T_V), sv(ti, T_V));
				info.kind = IK_RESOLVED;
				emit_var_get(c, r, vidx, info, NULL);
			} else {
				int r = push_ent(c, T_V, false, 0);
				emit_scope(o, inst);
				emit_var_get(c, r, vidx, info, NULL);
			}
			return;
		}
		default:
			fail(tr, at, "push of an unknown type");
			return;
		}
	}
	case 0xD9: { /* call */
		uint32_t fidx = word(tr, at + 1);
		int n = w & 0xffff;
		if (n > 64) { fail(tr, at, "call with too many arguments"); return; }
		int first = c->s.n - 1;
		for (int k = 0; k < n; k++)
			if (!pop_ent(c, T_V, &a, &ai)) return;
		if (n) {
			bput(o, "\t{ RValue argv_[%d] = {", n);
			for (int k = 0; k < n; k++)
				bput(o, "%s%s", k ? ", " : " ", sv(first - k, T_V));
			bput(o, " };\n");
		} else {
			bput(o, "\t{ RValue *argv_ = NULL;\n");
		}
		int r = push_ent(c, T_V, false, 0);
		/* pure builtins with an inline version in aot_api.h (a_bi_*) */
		static const struct { const char *name; int argc; } inl[] = {
			{ "round", 1 }, { "floor", 1 }, { "ceil", 1 }, { "abs", 1 }, { "sign", 1 },
			{ "array_length", 1 }, { "is_array", 1 },
		};
		const FuncDef *fd = fidx < (uint32_t)tr->gd->nfuncs ? &tr->gd->funcs[fidx] : NULL;
		const char *iname = NULL;
		for (size_t k = 0; fd && fd->code < 0 && fd->builtin >= 0 && k < sizeof inl / sizeof inl[0]; k++)
			if (inl[k].argc == n && strcmp(fd->name, inl[k].name) == 0)
				iname = inl[k].name;
		if (iname)
			bput(o, "\t%s = a_bi_%s(vm, A, %u, argv_);\n", sv(r, T_V), iname, fidx);
		else
			bput(o, "\t%s = A->call(vm, %u, %d, argv_);\n", sv(r, T_V), fidx, n);
		for (int k = 0; k < n; k++)
			bput(o, "\ta_release(argv_[%d]);\n", k);
		bput(o, "\t}\n");
		return;
	}
	case 0x99: { /* callv */
		int n = w & 0xffff;
		if (n > 64) { fail(tr, at, "call with too many arguments"); return; }
		Ent f, sf;
		int fi, si;
		if (!pop_ent(c, T_V, &f, &fi) || !pop_ent(c, T_V, &sf, &si)) return;
		int first = c->s.n - 1;
		for (int k = 0; k < n; k++)
			if (!pop_ent(c, T_V, &a, &ai)) return;
		if (n) {
			bput(o, "\t{ RValue argv_[%d] = {", n);
			for (int k = 0; k < n; k++)
				bput(o, "%s%s", k ? ", " : " ", sv(first - k, T_V));
			bput(o, " };\n");
		} else {
			bput(o, "\t{ RValue *argv_ = NULL;\n");
		}
		bput(o, "\tRValue fn_ = %s, self_ = %s;\n", sv(fi, T_V), sv(si, T_V));
		int r = push_ent(c, T_V, false, 0);
		bput(o, "\t%s = A->callv(vm, fn_, self_, %d, argv_);\n", sv(r, T_V), n);
		for (int k = 0; k < n; k++)
			bput(o, "\ta_release(argv_[%d]);\n", k);
		bput(o, "\ta_release(fn_); a_release(self_); }\n");
		return;
	}
	case 0xFF: { /* extended */
		switch (lo) {
		case -1: case -8: case -9:
			return;
		case -2: case -4: { /* pushaf, pushac */
			Ent ix, ar;
			int ii, ri;
			if (!pop_i32(c, &ii, &ix) || !pop_ent(c, T_V, &ar, &ri)) return;
			bput(o, "\t{ int64_t idx_ = %s; RValue a_ = %s;\n", sv(ii, T_I), sv(ri, T_V));
			int r = push_ent(c, T_V, false, 0);
			bput(o, "\t%s = A->%s(a_, idx_); a_release(a_); }\n", sv(r, T_V), lo == -2 ? "pushaf" : "pushac");
			return;
		}
		case -3: { /* popaf */
			Ent ix, ar, v;
			int ii, ri, vi;
			if (!pop_i32(c, &ii, &ix) || !pop_ent(c, T_V, &ar, &ri) || !pop_ent(c, T_V, &v, &vi)) return;
			bput(o, "\tA->popaf(%s, %s, %s); a_release(%s);\n", sv(ri, T_V), sv(ii, T_I), sv(vi, T_V), sv(ri, T_V));
			return;
		}
		case -5: /* setowner */
			if (!pop_i32(c, &ai, &a)) return;
			bput(o, "\tvm->array_owner = %s;\n", sv(ai, T_I));
			return;
		case -6: { /* isstaticok */
			int r = push_ent(c, T_I, false, 0);
			bput(o, "\t%s = A->static_done(vm, %d);\n", sv(r, T_I), tr->code);
			return;
		}
		case -7: /* setstatic */
			bput(o, "\tA->set_static_done(vm, %d);\n", tr->code);
			return;
		case -10: { /* isnullish: looks at the value on top */
			if (c->s.n == 0 || c->s.e[c->s.n - 1].t != T_V) { fail(tr, at, "isnullish without a value"); return; }
			int top = c->s.n - 1;
			int r = push_ent(c, T_I, false, 0);
			bput(o, "\t%s = %s.kind == VT_UNDEFINED || (%s.kind == VT_PTR && !%s.p);\n", sv(r, T_I), sv(top, T_V),
			     sv(top, T_V), sv(top, T_V));
			return;
		}
		default:
			fail(tr, at, "unknown extended op");
			return;
		}
	}
	default:
		fail(tr, at, "unknown opcode");
		return;
	}
}

static bool same_shape(const Shape *a, const Shape *b)
{
	if (a->n != b->n || a->nenv != b->nenv)
		return false;
	for (int i = 0; i < a->n; i++)
		if (a->e[i].t != b->e[i].t)
			return false;
	return true;
}

/* records the shape at a branch target / next instruction; returns true if it changed */
static bool merge_shape(Tr *tr, int at, const Shape *s)
{
	if (at < 0 || at >= tr->ninsn) {
		/* running off the end is a normal return; the shape there is kept for its
		 * cleanup (a loop's exit branch lands there: its locals must be released) */
		if (at == tr->ninsn) {
			if (!tr->shape[at]) {
				tr->shape[at] = malloc(sizeof(Shape));
				*tr->shape[at] = *s;
			} else if (!same_shape(tr->shape[at], s))
				fail(tr, at, "stack differs where paths meet");
			return false;
		}
		fail(tr, at, "branch outside the code");
		return false;
	}
	Shape *old = tr->shape[at];
	if (!old) {
		old = malloc(sizeof(Shape));
		*old = *s;
		tr->shape[at] = old;
		return true;
	}
	if (!same_shape(old, s)) {
		fail(tr, at, "stack differs where paths meet");
		return false;
	}
	bool changed = false;
	for (int i = 0; i < s->n; i++) {
		if (old->e[i].hasc && (!s->e[i].hasc || s->e[i].c != old->e[i].c)) {
			old->e[i].hasc = false;
			changed = true;
		}
	}
	return changed;
}

static void reset(Tr *tr)
{
	for (int i = 0; i <= tr->ninsn; i++) {
		free(tr->shape[i]);
		tr->shape[i] = NULL;
	}
}

/* Translates code entry 'code' into tr->out. Returns false (with tr->fail) when the
 * entry has to stay with the interpreter. */
static bool translate_once(Tr *tr);

static bool translate(Tr *tr)
{
	tr->c_locals = true;
	tr->need_map_locals = false;
	tr->nlocals = 0;
	bool ok = translate_once(tr);
	if (ok && tr->need_map_locals) {
		/* locals reached in a way only the frame's map supports: keep them there */
		tr->c_locals = false;
		tr->nlocals = 0;
		ok = translate_once(tr);
	}
	return ok;
}

static bool translate_once(Tr *tr)
{
	CodeEntry *ce = &tr->gd->code[tr->code];
	tr->base = ce->code;
	tr->end = ce->end;
	tr->ninsn = (int)((ce->end - ce->code) / 4);
	tr->fail = NULL;
	tr->out.n = 0;
	if (tr->ninsn <= 0) {
		fail(tr, 0, "empty");
		return false;
	}
	tr->shape = calloc(tr->ninsn + 1, sizeof(Shape *));
	tr->label = calloc(tr->ninsn + 1, 1);
	tr->declared = calloc(MAX_DEPTH * 5, 1);

	/* pass 1: shapes at every reachable instruction (worklist to a fixed point) */
	int *work = malloc((tr->ninsn + 1) * sizeof(int));
	uint8_t *queued = calloc(tr->ninsn + 1, 1);
	int nw = 0;
	Shape s0;
	memset(&s0, 0, sizeof(s0));
	merge_shape(tr, 0, &s0);
	work[nw++] = 0;
	queued[0] = 1;
	while (nw > 0 && !tr->fail) {
		int at = work[--nw];
		queued[at] = 0;
		Cur c = { tr, *tr->shape[at], at };
		int len = insn_len(tr, at);
		if (at + len > tr->ninsn) {
			fail(tr, at, "instruction runs past the end");
			break;
		}
		int succ[4], ns;
		bool falls;
		tr->out.n = 0;
		emit_insn(&c, at, len, succ, &ns, &falls);
		if (tr->fail)
			break;
		for (int k = 0; k < ns; k++) {
			Shape t = c.s;
			if (tr->base[at * 4 + 3] == 0xBA)
				t.nenv--;   /* pushenv's skip target: no env entered */
			else if (tr->base[at * 4 + 3] == 0xBB)
				t.nenv++;   /* popenv's loop back into the body: env still entered */
			if (succ[k] < 0 || succ[k] > tr->ninsn) {
				fail(tr, at, "branch outside the code");
				break;
			}
			tr->label[succ[k]] = 1;
			if (succ[k] < tr->ninsn && merge_shape(tr, succ[k], &t) && !queued[succ[k]]) {
				queued[succ[k]] = 1;
				work[nw++] = succ[k];
			}
		}
		if (falls && at + len < tr->ninsn && merge_shape(tr, at + len, &c.s) && !queued[at + len]) {
			queued[at + len] = 1;
			work[nw++] = at + len;
		}
	}
	free(work);
	free(queued);

	/* pass 2: emit in address order */
	tr->fin.n = 0;
	if (!tr->fail) {
		tr->out.n = 0;
		for (int at = 0; at < tr->ninsn && !tr->fail;) {
			int len = insn_len(tr, at);
			if (tr->label[at])
				bput(&tr->out, "L%d:;\n", at);
			if (!tr->shape[at]) {
				at += len;
				continue;
			}
			Cur c = { tr, *tr->shape[at], at };
			int succ[4], ns;
			bool falls;
			emit_insn(&c, at, len, succ, &ns, &falls);
			at += len;
			if (falls && at < tr->ninsn && !tr->shape[at])
				fail(tr, at, "falls into unreachable code");
			if (at == tr->ninsn && falls) {
				/* fell off the end: like exit */
				emit_cleanup(tr, &c.s);
				bput(&tr->out, "\treturn a_undef();\n");
			}
		}
		if (tr->label[tr->ninsn]) {
			/* the end label: a branch out of the code returns, so it cleans up like
			 * exit (it used to leak the locals: obj_parrallax's layer array and name
			 * strings every frame, ~0.4 KB, enough to run the Vita's heap dry) */
			bput(&tr->out, "L%d:;\n", tr->ninsn);
			if (tr->shape[tr->ninsn])
				emit_cleanup(tr, tr->shape[tr->ninsn]);
			else if (tr->c_locals)
				for (int k = 0; k < tr->nlocals; k++)
					bput(&tr->out, "\ta_release(L%d);\n", k);
			bput(&tr->out, "\treturn a_undef();\n");
		}
		if (!tr->fail) {
			Buf *f = &tr->fin;
			bput(f, "AOT_FN RValue c%d(VM *vm, const AotApi *A)\n{\n", tr->code);
			bput(f, "\tGMObject *tgt; int inst; (void)tgt; (void)inst;\n");
			bool envs = false;
			for (int i = 0; i < tr->ninsn; i++)
				if (tr->shape[i] && (tr->shape[i]->nenv > 0 || tr->base[i * 4 + 3] == 0xBA))
					envs = true;
			if (envs)
				bput(f, "\tAotEnv envs[%d];\n", MAX_ENV);
			static const char *const ctype[5] = { "double", "float", "int32_t", "int64_t", "RValue" };
			static const char *const cpre[5] = { "d", "f", "i", "l", "v" };
			for (int i = 0; i < MAX_DEPTH; i++)
				for (int k = 0; k < 5; k++)
					if (tr->declared[i * 5 + k])
						bput(f, "\t%s %s%d;\n", ctype[k], cpre[k], i);
			if (tr->c_locals)
				for (int k = 0; k < tr->nlocals; k++)
					bput(f, "\tRValue L%d = a_undef();   /* local %d */\n", k, tr->local_ids[k]);
			bput(f, "%.*s}\n\n", (int)tr->out.n, tr->out.p);
		}
	}
	reset(tr);
	free(tr->shape);
	free(tr->label);
	free(tr->declared);
	return tr->fail == NULL;
}

/* ------------------------------------------------------------- driver */

bool aot_translate(GameData *gd, AotSink sink, void *user, AotStats *st)
{
	bool verbose = st->verbose;
	memset(st, 0, sizeof(*st));
	st->verbose = verbose;
	Tr tr;
	memset(&tr, 0, sizeof(tr));
	tr.gd = gd;
	vinfo_init(gd);
	typedef struct { const char *why; int n; } Reason;
	Reason reasons[32];
	int nreasons = 0;
	bool good = true;
	for (int i = 0; i < gd->ncode && good; i++) {
		tr.code = i;
		if (translate(&tr)) {
			good = sink(user, i, tr.fin.p, tr.fin.n);
			st->translated++;
			if (!tr.c_locals)
				st->map_locals++;
		} else {
			st->skipped++;
			int k;
			for (k = 0; k < nreasons; k++)
				if (strcmp(reasons[k].why, tr.fail) == 0)
					break;
			if (k == nreasons && nreasons < 32)
				reasons[nreasons++] = (Reason){ tr.fail, 0 };
			if (k < nreasons)
				reasons[k].n++;
			if (st->verbose)
				fprintf(stderr, "  skip %s: %s at +%x\n", gd->code[i].name, tr.fail, tr.fail_at * 4);
		}
	}
	free(tr.out.p);
	free(tr.fin.p);
	if (st->verbose)
		for (int k = 0; k < nreasons; k++)
			fprintf(stderr, "  %5d left to the interpreter: %s\n", reasons[k].n, reasons[k].why);
	return good;
}

void aot_info_head(GameData *gd, uint32_t datawin_size, char *out, size_t n)
{
	snprintf(out, n, "#define AOT_INFO_HEAD 0x%08xu, %d, %uu, 0x%08xu, 0x%08xu, %d\n", AOT_MAGIC, AOT_ABI_VERSION,
	         datawin_size, aot_code_hash(gd), aot_var_hash(gd), gd->ncode);
}

/* aot_generate's output: files of about the same size, so they compile in parallel evenly */
typedef struct {
	const char *dir;
	int file_bytes, nfile;
	size_t in_file;
	FILE *f;
	bool *ok;
} Files;

static bool to_files(void *user, int code, const char *c, size_t n)
{
	Files *o = user;
	char path[1024];
	if (!o->f || o->in_file >= (size_t)o->file_bytes) {
		if (o->f)
			fclose(o->f);
		o->in_file = 0;
		snprintf(path, sizeof path, "%s/aot_%03d.c", o->dir, o->nfile++);
		o->f = fopen(path, "wb");
		if (!o->f) {
			fprintf(stderr, "cannot write %s\n", path);
			return false;
		}
		fprintf(o->f, "/* made by ptconvert from the player's data.win; not for distribution */\n"
		              "#define AOT_GENERATED 1\n#include \"aot_api.h\"\n\n");
	}
	fwrite(c, 1, n, o->f);
	o->in_file += n;
	o->ok[code] = true;
	return true;
}

bool aot_generate(GameData *gd, uint32_t datawin_size, const char *dir, int file_bytes, AotStats *st)
{
	char path[1024], head[256];
	bool *ok = calloc(gd->ncode, 1);
	Files o = { dir, file_bytes, 0, 0, NULL, ok };
	bool good = aot_translate(gd, to_files, &o, st);
	if (o.f)
		fclose(o.f);
	if (!good) {
		free(ok);
		return false;
	}
	FILE *f;

	/* what every code file (or Vita part) states about the data.win it was made from;
	 * build_code.py writes the tables of the Vita parts with it */
	snprintf(path, sizeof path, "%s/aot_info.h", dir);
	f = fopen(path, "wb");
	if (!f) {
		free(ok);
		return false;
	}
	aot_info_head(gd, datawin_size, head, sizeof head);
	fputs(head, f);
	fclose(f);

	snprintf(path, sizeof path, "%s/aot_table.c", dir);
	f = fopen(path, "wb");
	if (!f) {
		free(ok);
		return false;
	}
	fprintf(f, "/* made by ptconvert from the player's data.win; not for distribution */\n"
	           "#define AOT_GENERATED 1\n#include \"aot_api.h\"\n#include \"aot_info.h\"\n\n");
	for (int i = 0; i < gd->ncode; i++)
		if (ok[i])
			fprintf(f, "RValue c%d(VM *vm, const AotApi *A);\n", i);
	fprintf(f, "\nstatic const AotFn fns[%d] = {\n", gd->ncode);
	for (int i = 0; i < gd->ncode; i++)
		if (ok[i])
			fprintf(f, "\t[%d] = c%d,\n", i, i);
	fprintf(f, "};\n\nAOT_EXPORT const AotInfo pt_code_info = { AOT_INFO_HEAD, %d, 0, fns };\n", gd->ncode);
	fprintf(f, "\n/* the compiler runtime brings a writable __stack_chk_guard; the Vita maps code files\n"
	           " * read-only, so it is replaced by a constant */\n"
	           "#ifdef AOT_VITA\nAOT_EXPORT const unsigned __stack_chk_guard = 0x5054c0deu;\n#endif\n");
	fclose(f);
	free(ok);
	return true;
}
