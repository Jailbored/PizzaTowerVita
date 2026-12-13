/* Helpers shared by the built-in function files. */
#ifndef BUILTINS_H
#define BUILTINS_H

#include "gm.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BI(name) static void bi_##name(VM *vm, RValue *ret, int argc, RValue *args)
#define REG(name) { #name, bi_##name }
#define UNUSED (void)vm; (void)ret; (void)argc; (void)args

static inline double ARGR(int argc, RValue *args, int i) { return i < argc ? rv_to_real(args[i]) : 0; }
static inline int64_t ARGI(int argc, RValue *args, int i) { return i < argc ? rv_to_int(args[i]) : 0; }
static inline bool ARGB(int argc, RValue *args, int i) { return i < argc ? rv_to_bool(args[i]) : false; }
static inline const char *ARGS(int argc, RValue *args, int i)
{
	return (i < argc && args[i].kind == VT_STRING) ? args[i].s->text : "";
}

#define R(i) ARGR(argc, args, (i))
#define I(i) ARGI(argc, args, (i))
#define B(i) ARGB(argc, args, (i))
#define S(i) ARGS(argc, args, (i))

/* paths: reads look in the save folder first, then the game folder */
extern char g_game_dir[512];
extern char g_save_dir[512];
void path_for_read(const char *name, char *out, size_t n);
void path_for_write(const char *name, char *out, size_t n);

/* shared state from builtins_vars.c */
extern int32_t g_view_camera[8];
extern bool g_view_visible[8];
extern bool g_view_enabled;

/* the code entry currently running (vm.c) */
int vm_current_code(void);
void vm_backtrace(VM *vm, char *out, size_t n);
GMObject *vm_statics_for(VM *vm, int code);

double rng_real(void);
void rng_seed(uint32_t s);

/* ds_map access for json/async (builtins_core.c) */
int dsmap_new(void);
void dsmap_put(int id, RValue key, RValue val);   /* takes ownership of both */

/* input state (builtins_game.c), updated once per frame by the frontend */
extern bool g_key_down[256], g_key_pressed[256], g_key_released[256];
void input_set_key(int key, bool down);
void input_end_frame(void);
void input_mouse_press(double wx, double wy);   /* left button or touch, 0..1 across the window */
void input_pad_connect(int slot, bool connected);
void input_pad_button(int slot, int button, bool down);   /* button = GameMaker gp_* constant */
void input_pad_axis(int slot, int axis, double v);        /* axis = gp_axislh .. gp_axisrv */
void input_pad_set_rumble(void (*fn)(int slot, double l, double r));

void async_dispatch(VM *vm);

extern const Builtin core_builtins[];
extern const Builtin game_builtins[];
extern const Builtin draw_builtins[];
extern const Builtin particle_builtins[];
extern VM *g_vm_for_log;

#endif
