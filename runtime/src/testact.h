/* Test actions shared by the headless and window builds:
 * --goto ROOM@FRAME, --destroy OBJECT@FRAME, --create OBJECT@FRAME:X,Y,
 * --move OBJECT@FRAME:X,Y (moves the first instance),
 * --setglobal NAME@FRAME:VALUE (a number, or else a string),
 * --setvar OBJECT.VAR@FRAME:VALUE (sets a variable of the first instance),
 * --vkey CODE@FRAME[+HOLD] (holds a keyboard key, like the window build's --key; the Vita
 *   reads it from testact.txt, which has no other way to press keys),
 * --list OBJECT@FRAME (prints where each instance of OBJECT and its children is) */
#ifndef TESTACT_H
#define TESTACT_H
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { ACT_GOTO, ACT_DESTROY, ACT_CREATE, ACT_MOVE, ACT_SETGLOBAL, ACT_SETVAR, ACT_KEY, ACT_LIST, ACT_SWITCHCHAR, ACT_CLICK };
typedef struct { int kind, frame, hold; char name[96]; double x, y; char val[96]; } TestAct;

static void run_act(VM *vm, const TestAct *a)
{
	GameData *gd = vm->data;
	if (a->kind == ACT_KEY) {
		input_set_key(atoi(a->name), true);
		return;
	}
	if (a->kind == ACT_SWITCHCHAR) {   /* --switchchar x@FRAME: the Vita's L button */
		dbg_switch_char(vm);
		return;
	}
	if (a->kind == ACT_CLICK) {   /* --click x@FRAME:X,Y (0..1 across the screen) */
		input_mouse_press(a->x, a->y);
		return;
	}
	if (a->kind == ACT_GOTO) {
		for (int r = 0; r < gd->nrooms; r++)
			if (strcmp(gd->rooms[r].name, a->name) == 0) {
				RValue arg = rv_real(r), ret = rv_undef();
				builtin_call(vm, builtin_lookup("room_goto"), &ret, 1, &arg);
				fprintf(stderr, "[test] goto %s\n", a->name);
				return;
			}
		fprintf(stderr, "[test] no room %s\n", a->name);
		return;
	}
	if (a->kind == ACT_SETGLOBAL) {
		char *end;
		double d = strtod(a->val, &end);
		RValue args[2] = { rv_str(a->name), (*a->val && !*end) ? rv_real(d) : rv_str(a->val) }, ret = rv_undef();
		builtin_call(vm, builtin_lookup("variable_global_set"), &ret, 2, args);
		fprintf(stderr, "[test] global.%s = %s\n", a->name, a->val);
		rv_release(args[0]);
		rv_release(args[1]);
		rv_release(ret);
		return;
	}
	if (a->kind == ACT_LIST && strcmp(a->name, "all") == 0) {   /* every instance */
		int n = 0;
		for (Instance *in = vm->instances; in; in = in->next_all)
			if (!in->destroyed) {
				fprintf(stderr, "[test] all %d (%s) at %.0f,%.0f\n", in->id, gd->objects[in->object_index].name, in->x, in->y);
				n++;
			}
		fprintf(stderr, "[test] %d instances\n", n);
		return;
	}
	char oname[96], *var = NULL;
	snprintf(oname, sizeof oname, "%s", a->name);
	if (a->kind == ACT_SETVAR && (var = strchr(oname, '.')) != NULL)
		*var++ = 0;
	int obj = data_find_object(gd, oname);
	if (obj < 0) {
		fprintf(stderr, "[test] no object %s\n", a->name);
		return;
	}
	if (a->kind == ACT_CREATE) {
		RValue args[4] = { rv_real(a->x), rv_real(a->y), rv_real(0), rv_real(obj) }, ret = rv_undef();
		builtin_call(vm, builtin_lookup("instance_create_depth"), &ret, 4, args);
		fprintf(stderr, "[test] created %s at %.0f,%.0f\n", a->name, a->x, a->y);
		rv_release(ret);
		return;
	}
	if (a->kind == ACT_LIST) {
		int n = 0;
		for (Instance *in = vm->instances; in; in = in->next_all)
			if (!in->destroyed && obj_is_child(vm, in->object_index, obj)) {
				double v[2] = { 0, 0 };   /* state, vsp */
				for (int k = 0; k < 2; k++) {
					RValue args[2] = { rv_real(in->id), rv_str(k ? "vsp" : "state") }, ret = rv_undef();
					builtin_call(vm, builtin_lookup("variable_instance_get"), &ret, 2, args);
					if (ret.kind == VT_REAL || ret.kind == VT_INT32 || ret.kind == VT_INT64)
						v[k] = rv_to_real(ret);
					rv_release(args[1]);
					rv_release(ret);
				}
				fprintf(stderr, "[test] %s %d (%s) at %.0f,%.0f f%d y %.2f (%.2f) vsp %.2f state %.0f sprite %d\n",
				        a->name, in->id, gd->objects[in->object_index].name, in->x, in->y, (int)vm->frame, in->y, in->yprevious,
				        v[1], v[0], in->sprite_index);
				n++;
			}
		fprintf(stderr, "[test] %d instances of %s\n", n, a->name);
		return;
	}
	for (Instance *in = vm->instances; in; in = in->next_all)
		if (!in->destroyed && obj_is_child(vm, in->object_index, obj)) {
			if (a->kind == ACT_SETVAR && var) {
				char *end;
				double d = strtod(a->val, &end);
				RValue args[3] = { rv_real(in->id), rv_str(var), (*a->val && !*end) ? rv_real(d) : rv_str(a->val) };
				RValue ret = rv_undef();
				builtin_call(vm, builtin_lookup("variable_instance_set"), &ret, 3, args);
				fprintf(stderr, "[test] %s %d .%s = %s\n", oname, in->id, var, a->val);
				rv_release(args[1]);
				rv_release(args[2]);
				rv_release(ret);
				return;
			}
			if (a->kind == ACT_MOVE) {
				in->x = a->x;
				in->y = a->y;
				inst_touch(in);
				fprintf(stderr, "[test] moved %s %d to %.0f,%.0f\n", a->name, in->id, a->x, a->y);
				return;
			}
			fprintf(stderr, "[test] destroy %s %d\n", a->name, in->id);
			GMObject *self = vm->self;
			vm->self = (GMObject *)in;
			RValue ret = rv_undef();
			builtin_call(vm, builtin_lookup("instance_destroy"), &ret, 0, NULL);
			vm->self = self;
			return;
		}
	fprintf(stderr, "[test] no instance of %s\n", a->name);
}

#define TESTACT_MAX 256

/* parses one test-action switch at argv[*i]; returns false if it is not one */
static bool testact_parse(int argc, char **argv, int *i, TestAct *acts, int *nacts)
{
	static const struct { const char *opt; int kind; } opts[] = {
		{ "--goto", ACT_GOTO }, { "--destroy", ACT_DESTROY }, { "--create", ACT_CREATE },
		{ "--move", ACT_MOVE }, { "--setglobal", ACT_SETGLOBAL }, { "--setvar", ACT_SETVAR },
		{ "--vkey", ACT_KEY }, { "--list", ACT_LIST }, { "--switchchar", ACT_SWITCHCHAR }, { "--click", ACT_CLICK },
	};
	int kind = -1;
	for (int k = 0; k < (int)(sizeof opts / sizeof opts[0]); k++)
		if (strcmp(argv[*i], opts[k].opt) == 0)
			kind = opts[k].kind;
	if (kind < 0 || *i + 1 >= argc || *nacts >= TESTACT_MAX)
		return false;
	TestAct *a = &acts[(*nacts)++];
	memset(a, 0, sizeof *a);
	a->kind = kind;
	char buf[200];
	snprintf(buf, sizeof buf, "%s", argv[++*i]);
	char *at = strchr(buf, '@');
	if (at) {
		a->frame = atoi(at + 1);
		char *plus = strchr(at, '+');
		a->hold = plus ? atoi(plus + 1) : 0;
		char *colon = strchr(at, ':');
		if (colon) {
			snprintf(a->val, sizeof a->val, "%s", colon + 1);
			sscanf(colon + 1, "%lf,%lf", &a->x, &a->y);
		}
		*at = 0;
	}
	snprintf(a->name, sizeof a->name, "%s", buf);
	return true;
}

static void testact_frame(VM *vm, int frame, const TestAct *acts, int nacts)
{
	for (int k = 0; k < nacts; k++) {
		if (frame == acts[k].frame)
			run_act(vm, &acts[k]);
		if (acts[k].kind == ACT_KEY && frame == acts[k].frame + (acts[k].hold > 0 ? acts[k].hold : 1))
			input_set_key(atoi(acts[k].name), false);
	}
}
#endif
