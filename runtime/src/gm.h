/* Core types for the GameMaker-compatible runtime.
 *
 * The runtime executes the bytecode in the player's own data.win. It is written
 * from observed file formats and bytecode behaviour; no YoYo code is used.
 */
#ifndef GM_H
#define GM_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <math.h>

/* ---------------------------------------------------------------- values */

enum {
	VT_REAL = 0,
	VT_STRING = 1,
	VT_ARRAY = 2,
	VT_PTR = 3,
	VT_UNDEFINED = 5,
	VT_OBJECT = 6,      /* struct, instance or method */
	VT_INT32 = 7,
	VT_INT64 = 10,
	VT_BOOL = 13,
};

typedef struct GMString GMString;
typedef struct GMArray GMArray;
typedef struct GMObject GMObject;

/* 16 bytes on both 32- and 64-bit targets, like the VM's own stack slots. */
typedef struct RValue {
	union {
		double r;
		int64_t i64;
		int32_t i32;
		GMString *s;
		GMArray *a;
		GMObject *o;
		void *p;
	};
	uint32_t flags;
	uint32_t kind;
} RValue;

struct GMString {
	int refs;
	int len;
	int ascii;            /* -1 unknown, else 1 if every byte < 0x80 (char index == byte index) */
	int ci, bi;           /* last char index looked up and its byte offset (UTF-8 text) */
	char text[];          /* NUL-terminated */
};

struct GMArray {
	int refs;
	int len, cap;
	int64_t owner;        /* copy-on-write owner, see setowner */
	RValue *items;
};

/* Simple open-addressing map from variable id to value. */
typedef struct VarMap {
	int32_t *keys;        /* -1 = empty */
	RValue *vals;
	int count, cap;
} VarMap;

enum { OBJ_STRUCT, OBJ_INSTANCE, OBJ_METHOD };

struct GMObject {
	int refs;
	int type;
	VarMap vars;
	struct GMObject *static_parent;  /* constructor statics, or NULL */
	int ctor;                        /* code index of constructor, -1 */
};

typedef struct Method {
	GMObject hdr;
	int func;             /* code index, or builtin index if is_builtin */
	bool is_builtin;
	RValue self;          /* bound self, VT_UNDEFINED when unbound */
} Method;

#define MAX_ALARMS 12

typedef struct Instance {
	GMObject hdr;
	int32_t id;
	int object_index;
	bool destroyed, active, visible, persistent, solid;
	bool dying;            /* Destroy event running: a nested instance_destroy is ignored */
	bool created;
	double x, y, xstart, ystart, xprevious, yprevious;
	double hspeed, vspeed, speed, direction, friction, gravity, gravity_direction;
	int sprite_index, mask_index;
	double image_index, image_speed, image_xscale, image_yscale, image_angle, image_alpha;
	uint32_t image_blend;
	double depth;
	int layer;
	int alarm[MAX_ALARMS];
	struct Instance *next_all;       /* creation order list */
	/* collision bounding box cache (collision.c): valid while these inputs match */
	bool cb_valid, cb_ok;
	int cb_spr;
	double cb_x, cb_y, cb_xs, cb_ys, cb_ang;
	double cb_l, cb_t, cb_r, cb_b;
	/* collision grid (collision.c): creation serial (= instance order), the cell range the
	 * grids hold the instance under, and the queue mark set when anything its bounding box
	 * depends on changes (x, y, scale, angle, sprite, mask): every such write must call
	 * inst_touch, or the grids go stale */
	uint32_t serial, g_stamp;
	int32_t g_c0, g_r0, g_c1, g_r1;
	bool g_known, g_has_range, g_big, geo_queued;
	/* collision.c: shape inputs when the collision cache last saw this instance */
	bool cm_known;
	int cm_spr;
	double cm_x, cm_y, cm_xs, cm_ys, cm_ang;
} Instance;

/* ------------------------------------------------------------------ data */

typedef struct CodeEntry {
	const char *name;
	const uint8_t *code;   /* start of this entry's bytecode (blob + offset) */
	const uint8_t *end;    /* end of the shared blob */
	uint16_t locals, args;
	GMObject *statics;     /* static variables, created on first use */
	bool static_done;
} CodeEntry;

enum { VAR_USER, VAR_BUILTIN };

typedef struct VarDef {
	const char *name;
	int32_t inst_type;
	int32_t var_id;        /* user slot id (self/global), local index */
	int builtin;           /* builtin variable id, or -1 */
} VarDef;

typedef struct FuncDef {
	const char *name;
	int code;              /* code index for script functions, or -1 */
	int builtin;           /* builtin index, or -1 */
} FuncDef;

typedef struct ObjEvent {
	int type, sub;
	int code;
} ObjEvent;

typedef struct GMObjectDef {
	const char *name;
	int sprite, mask, parent;
	bool visible, solid, persistent;
	int depth;
	ObjEvent *events;
	int nevents;
} GMObjectDef;

/* Where one image (sprite frame, tileset, font sheet) lives on a texture. */
typedef struct TexItem {
	int sx, sy, sw, sh;    /* source rectangle on the texture */
	int tx, ty, tw, th;    /* placement inside the image's full box (trimmed) */
	int bw, bh;            /* full box size */
	int tex;               /* texture id: page index, or a runtime texture */
} TexItem;

typedef struct TexPage {
	uint32_t blob, len;    /* file offset and length of the 2zoq blob (in the pack: of the atlas) */
	int w, h;
	int format;            /* pack atlases: 0 = RGBA8, 1 = 8-bit paletted */
	int codec;             /* pack atlases: 0 = stored, 1 = LZ4 block */
} TexPage;

typedef struct Sprite {
	const char *name;
	int width, height;
	int origin_x, origin_y;
	int bbox_left, bbox_right, bbox_top, bbox_bottom;
	int nframes;
	float speed;
	int speed_type;        /* 0 = frames per second, 1 = frames per game frame */
	int *frames;           /* TexItem index per frame */
	int sep_masks;         /* 0 = rectangle, 1 = precise, 2 = rotated rectangle */
	int nmasks;            /* precise masks: 1 bit per pixel, rows padded to bytes */
	const uint8_t *masks;  /* nmasks * mask_stride * height bytes (in the file) */
	int mask_stride;
	bool nineslice;         /* nine-slice enabled (SPRT v3) */
	int ns_border[4];      /* left, top, right, bottom */
	int ns_mode[5];        /* left, top, right, bottom, centre: 0 stretch, 1 repeat, 2 mirror, 3 blank repeat, 4 hide */
} Sprite;

typedef struct Tileset {
	const char *name;
	int item;              /* TexItem of the whole sheet */
	int tile_w, tile_h, border_x, border_y, columns, frames, count;
	int64_t frame_time;    /* microseconds per animation frame */
	const uint32_t *ids;   /* count * frames tile ids (in the file) */
} Tileset;

typedef struct Glyph {
	int ch, x, y, w, h, shift, offset;
} Glyph;

typedef struct FontDef {
	const char *name;
	int item;
	float size;
	int first, last;
	float sx, sy;
	int ascender_offset, ascender;
	Glyph *glyphs;
	int nglyphs;
} FontDef;

typedef struct ShaderDef {
	const char *name;
	const char *vs, *fs;         /* desktop GLSL */
	const char *es_vs, *es_fs;   /* GLSL ES */
} ShaderDef;

typedef struct RoomView {
	bool enabled;
	int vx, vy, vw, vh, px, py, pw, ph, bx, by, sx, sy, follow;
} RoomView;

typedef struct RoomInst {
	double x, y;
	int object, id, creation_code, pre_create_code;
	float sx, sy, image_speed, rotation;
	int image_index;
	uint32_t color;
} RoomInst;

typedef struct RoomLayer {
	const char *name;
	int id, type, depth;
	float x, y, hspeed, vspeed;
	bool visible;
	uint32_t data;         /* file offset of the type-specific data */
} RoomLayer;

typedef struct Room {
	const char *name;
	int width, height, speed;
	bool persistent;
	uint32_t bg_color;
	bool draw_bg_color;
	int creation_code;
	uint32_t flags;        /* bit 0: views enabled */
	RoomView views[8];
	RoomInst *insts;
	int ninsts;
	RoomLayer *layers;
	int nlayers;
} Room;

typedef struct GameData {
	uint8_t *file;
	size_t size;
	uint32_t datawin_size;  /* of the whole file (size is less when a pack is used) */
	const char *name;
	int bytecode;
	int win_w, win_h;

	const char **strings;
	int nstrings;

	CodeEntry *code;
	int ncode;
	VarDef *vars;
	int nvars;
	FuncDef *funcs;
	int nfuncs;

	GMObjectDef *objects;
	int nobjects;
	Sprite *sprites;
	int nsprites;
	Room *rooms;
	int nrooms;
	TexItem *items;
	int nitems, cap_items;
	TexPage *pages;        /* data.win pages, or the pack's atlases when packed */
	int npages;
	bool packed;
	Tileset *tilesets;
	int ntilesets;
	FontDef *fonts;
	int nfonts;
	ShaderDef *shaders;
	int nshaders;

	const char **script_names;  /* SCPT: script index -> name */
	int *script_code;           /* SCPT: script index -> code index */
	bool *script_ctor;          /* SCPT: constructor flag */
	int nscripts;
	int *code_script;           /* code index -> script index, or -1 */

	int *global_init_code;      /* GLOB: code run at game start */
	int nglobal_init;
	int *room_order;            /* GEN8 room order */
	int nroom_order;

	/* Variable names share one id space (self, global, struct members,
	 * locals), so struct access by name and by bytecode agree. */
	struct NameMap *names;
	char **var_names;
	int nvar_names, cap_var_names;
} GameData;

/* --------------------------------------------------------------- runtime */

typedef struct VM VM;

typedef void (*BuiltinFn)(VM *vm, RValue *ret, int argc, RValue *args);

typedef struct Builtin {
	const char *name;
	BuiltinFn fn;
} Builtin;

typedef struct EnvFrame {
	GMObject *self, *other;
	GMObject **targets;
	int ntargets, index;
} EnvFrame;

#define VM_STACK_BYTES (512 * 1024)

struct VM {
	GameData *data;
	uint8_t *stack;
	int sp;

	GMObject *self, *other;     /* current self/other */
	GMObject *global;
	int64_t array_owner;

	Instance *instances;        /* creation-order list (head) */
	Instance **inst_by_slot;    /* id lookup table */
	int inst_cap;
	int ninstances;
	int32_t next_id;

	int room, next_room;
	bool room_change, game_end, game_restart;
	int room_speed;
	uint64_t frame;
	int event_type, event_number;
	int depth;                  /* call depth */

	/* event currently executing, for event_inherited */
	int ev_object, ev_type, ev_sub;

	struct RtLayer *layers;
	int nlayers, cap_layers;
	int32_t next_layer_id;

	int room_width, room_height;
	bool room_first;
	int32_t last_room_inst_id;

	bool trace;
	int unimplemented_hits;
};

/* Asset layer elements */
typedef struct LayerSprite {
	int32_t id;
	const char *name;
	int sprite;
	double x, y, sx, sy, index, speed, angle, alpha;
	int speed_type;      /* 0 = frames per second, 1 = per game frame */
	uint32_t blend;
	bool visible;
} LayerSprite;

typedef struct LayerTile {
	int32_t id;
	int sprite;
	double x, y, sx, sy, alpha;
	int left, top, w, h;
	uint32_t blend;
	bool visible;
} LayerTile;

/* Runtime layer (room layers plus ones created by layer_create). */
typedef struct RtLayer {
	int32_t id;
	char *name;
	int type;            /* 1 background, 2 instances, 3 assets, 4 tiles, 6 effect */
	double depth, x, y, hspeed, vspeed;
	bool visible;
	int bg_sprite;       /* background layers */
	double bg_index, bg_speed;
	int bg_speed_type;   /* the layer's own unit: 0 = frames per second, 1 = per game frame */
	bool bg_htiled, bg_vtiled, bg_stretch, bg_visible;
	uint32_t bg_blend;
	double bg_alpha;
	int tileset;         /* tile layers */
	int tiles_w, tiles_h;
	uint32_t *tiles;
	LayerSprite *sprites;  /* asset layers */
	int nsprites;
	LayerTile *ltiles;
	int nltiles;
	int script_begin, script_end;   /* code run before / after it is drawn (layer_script_begin), -1 none */
	bool deleted;
} RtLayer;

/* value.c */
GMString *str_new(const char *s, int len);
GMString *str_from(const char *s);
/* The small value helpers are inline: the interpreter calls them tens of thousands of
 * times a frame, and as calls into value.c they cost more than their work. The rare
 * paths (freeing, string conversion) stay out of line. */
void rv_release_slow(RValue v);
double rv_to_real_slow(RValue v);
int64_t rv_to_int_slow(RValue v);

static inline void rv_retain(RValue v)
{
	switch (v.kind) {
	case VT_STRING: if (v.s) v.s->refs++; break;
	case VT_ARRAY: if (v.a) v.a->refs++; break;
	case VT_OBJECT: if (v.o) v.o->refs++; break;
	}
}
static inline void rv_release(RValue v)
{
	if (v.kind == VT_STRING || v.kind == VT_ARRAY || v.kind == VT_OBJECT)
		rv_release_slow(v);
}
static inline RValue rv_real(double d) { RValue v = {0}; v.r = d; v.kind = VT_REAL; return v; }
static inline RValue rv_int(int32_t i) { RValue v = {0}; v.i32 = i; v.kind = VT_INT32; return v; }
static inline RValue rv_int64(int64_t i) { RValue v = {0}; v.i64 = i; v.kind = VT_INT64; return v; }
static inline RValue rv_bool(bool b) { RValue v = {0}; v.r = b ? 1.0 : 0.0; v.kind = VT_BOOL; return v; }
static inline RValue rv_undef(void) { RValue v = {0}; v.kind = VT_UNDEFINED; return v; }
static inline RValue rv_strobj(GMString *s) { RValue v = {0}; v.s = s; v.kind = VT_STRING; return v; }   /* takes ownership */
static inline RValue rv_array(GMArray *a) { RValue v = {0}; v.a = a; v.kind = VT_ARRAY; return v; }     /* takes ownership */
static inline RValue rv_copy(RValue v) { rv_retain(v); return v; }   /* retained copy */
/* floor / ceil / nearbyint without the libm call for |v| < 2^31 (an int conversion and a
 * compare; ARMv7 has no rounding instruction, so libm does it in software). Same results,
 * including the sign of zero; anything else (large, NaN, inf) goes to libm. */
static inline double gm_floor(double v)
{
	if (!(fabs(v) < 2147483647.0))
		return floor(v);
	double t = (double)(int)v;
	if (t > v)
		t -= 1;
	return t == 0 ? copysign(0.0, v) : t;
}

static inline double gm_ceil(double v)
{
	if (!(fabs(v) < 2147483647.0))
		return ceil(v);
	double t = (double)(int)v;
	if (t < v)
		t += 1;
	return t == 0 ? copysign(0.0, v) : t;
}

static inline double gm_nearbyint(double v)   /* ties to even, as nearbyint in the default mode */
{
	if (!(fabs(v) < 2147483647.0))
		return nearbyint(v);
	int i = (int)v;
	double t = (double)i, f = v - t;
	if (f > 0.5 || (f == 0.5 && (i & 1)))
		t += 1;
	else if (f < -0.5 || (f == -0.5 && (i & 1)))
		t -= 1;
	return t == 0 ? copysign(0.0, v) : t;
}

static inline bool rv_is_number(RValue v)
{
	return v.kind == VT_REAL || v.kind == VT_INT32 || v.kind == VT_INT64 || v.kind == VT_BOOL;
}
static inline double rv_to_real(RValue v)
{
	if (v.kind == VT_REAL || v.kind == VT_BOOL)
		return v.r;
	if (v.kind == VT_INT32)
		return v.i32;
	return rv_to_real_slow(v);
}
/* llround, exactly (d - (double)t is exact whenever d has a fractional part), without the C
 * library's llround, which was ~5% of a busy frame (every instance id and ds index is a real) */
static inline int64_t gm_llround(double d)
{
	if (!(d > -9.0e18 && d < 9.0e18))
		return (int64_t)llround(d);
	int64_t t = (int64_t)d;
	double f = d - (double)t;
	if (f >= 0.5)
		t++;
	else if (f <= -0.5)
		t--;
	return t;
}
static inline int64_t rv_to_int(RValue v)
{
	if (v.kind == VT_INT32)
		return v.i32;
	if (v.kind == VT_INT64)
		return v.i64;
	if (v.kind == VT_REAL || v.kind == VT_BOOL)
		return gm_llround(v.r);
	return rv_to_int_slow(v);
}
static inline bool rv_to_bool(RValue v)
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
RValue rv_str(const char *s);
RValue rv_strn(const char *s, int len);
RValue rv_obj(GMObject *o);             /* retains */
bool rv_is_string(RValue v);
const char *rv_kind_name(RValue v);
GMString *rv_to_string(RValue v);       /* new reference */
bool rv_equal(RValue a, RValue b);
int rv_compare(RValue a, RValue b, bool *ok);

GMArray *arr_new(int len);
RValue arr_get(GMArray *a, int64_t i);
void arr_set(GMArray *a, int64_t i, RValue v);  /* takes ownership of v */

void vm_init_map(VarMap *m);
RValue *vm_map_get(VarMap *m, int32_t key);
void vm_map_set(VarMap *m, int32_t key, RValue v);  /* takes ownership */
bool vm_map_remove(VarMap *m, int32_t key);
void vm_map_free(VarMap *m);

GMObject *struct_new(void);
void obj_release(GMObject *o);

/* data.c */
GameData *data_load(const char *path);
int data_find_code(GameData *gd, const char *name);
int data_find_object(GameData *gd, const char *name);
int data_find_script(GameData *gd, const char *name);
int name_id(GameData *gd, const char *name, bool create);

/* Function references pushed as values: scripts use their SCPT index,
 * builtins are offset so the two never collide. */
#define FUNCREF_BUILTIN_BASE 1000000

/* vm.c */
VM *vm_new(GameData *gd);
RValue vm_run_code(VM *vm, int code, GMObject *self, GMObject *other, int argc, RValue *args);
RValue vm_call_method(VM *vm, RValue method, GMObject *self, int argc, RValue *args);
/* aot_load.c: hooks in a code file made by ptconvert (false if missing or not matching) */
bool aot_load(GameData *gd, uint32_t datawin_size, const char *path);
/* Vita: loads pt.code's parts into executable memory before vitaGL claims the free memory */
bool aot_preload(const char *path);
GMObject *vm_resolve_instance(VM *vm, RValue target);
void vm_error(VM *vm, const char *fmt, ...);
void vm_log(const char *fmt, ...);
void dbg_switch_char(VM *vm);   /* levelselect.c: the debug command switch_char */

/* builtin variables (builtins_vars.c) */
int bvar_lookup(const char *name);
bool bvar_get(VM *vm, GMObject *target, int bvar, int index, RValue *out);
bool bvar_set(VM *vm, GMObject *target, int bvar, int index, RValue v);
bool bvar_is_array(int bvar);

/* builtin functions (builtins.c) */
int builtin_lookup(const char *name);
const Builtin *builtin_get(int index);
int inst_collect_buf(VM *vm, RValue target, GMObject **buf, int cap, GMObject ***out);
bool builtin_logging(void);
bool input_check_rv(int which, RValue a, RValue b);   /* builtins_game.c */
void builtin_call(VM *vm, int index, RValue *ret, int argc, RValue *args);

/* instance.c */
Instance *inst_create(VM *vm, double x, double y, int object, int32_t id, bool run_create);
Instance *inst_find(VM *vm, int32_t id);
void fmod_release_orphans(VM *vm);   /* builtins_game.c */
void inst_destroy(VM *vm, Instance *inst, bool run_event);
bool obj_is_child(VM *vm, int object, int ancestor);
int inst_collect(VM *vm, RValue target, GMObject ***out);
/* Like inst_collect, but returns a read-only view that stays valid only until instances
 * are next created, destroyed or (de)activated; no allocation. For collision queries. */
int inst_view(VM *vm, RValue target, GMObject *const **out);
/* bumped whenever the set of live, active instances or their order changes */
extern unsigned g_inst_gen;
void inst_lists_activated(VM *vm, Instance *in);
void inst_lists_deactivated(VM *vm, Instance *in);
extern uint32_t g_inst_serial;
bool event_perform(VM *vm, Instance *inst, int object, int type, int sub);
/* levelselect.c: boot into the game's level select with every level (see there) */
extern bool g_lsel_enabled;
void lsel_pre_step(VM *vm);
void lsel_post_step(VM *vm);
/* collision grid upkeep (collision.c) */
void inst_geo_moved(Instance *in);
/* collision.c: an instance of this object list slot (object, or nobjects = all) was added or removed */
void col_gen_bump(int slot);
static inline void inst_touch(Instance *in) { if (!in->geo_queued) inst_geo_moved(in); }
void col_geo_drain(VM *vm);
void col_grid_add(VM *vm, int slot, Instance *in);
void col_grid_remove(VM *vm, int slot, Instance *in);
/* instances of target whose bounding box may touch the box l..r, t..b (a superset of the
 * ones that do), in instance order; *buf grows as needed and stays the caller's */
const void *vm_aot_any_fn(void);
int vm_aot_index_at(uintptr_t pc);
bool col_grid_off(void);   /* PT_NO_GRID=1: the full lists, as before the grid */
int col_candidates(VM *vm, RValue target, double l, double t, double r, double b, Instance ***buf, int *cap);
/* does the object (or a parent) have that event? (cached lookup) */
bool object_has_event(VM *vm, int object, int type, int sub);
bool event_anyone(VM *vm, int type, int sub);   /* any object has this event at all */
int event_view(VM *vm, int type, int sub, GMObject *const **out);   /* instances with that event, or -1 */
bool event_inherited_call(VM *vm);
void event_for_all(VM *vm, int type, int sub);
void room_goto(VM *vm, int room);
RtLayer *layer_find(VM *vm, int32_t id);
RtLayer *layer_find_name(VM *vm, const char *name);
RtLayer *layer_new(VM *vm, double depth, const char *name);
void inst_bbox(VM *vm, Instance *in, double *l, double *t, double *r, double *b);
bool view_rect(int view, double *x, double *y, double *w, double *h);   /* draw.c: false if the view is off */
Instance *collide_at(VM *vm, Instance *self, double x, double y, RValue target);
bool inst_overlap(VM *vm, Instance *a, Instance *b);
bool inst_point(VM *vm, Instance *in, double px, double py);
bool inst_rect(VM *vm, Instance *in, double l, double t, double r, double b);
bool inst_line(VM *vm, Instance *in, double x1, double y1, double x2, double y2);
bool inst_ellipse(VM *vm, Instance *in, double l, double t, double r, double b);
bool inst_has_mask(VM *vm, Instance *in);
void particles_step(void);
int particles_systems(double *depths, int *ids, int max);
void particles_draw(int sys);
void col_set_precise(bool on);
int collide_all_at(VM *vm, Instance *self, double x, double y, RValue target, Instance ***out);
void game_start(VM *vm);
void game_frame(VM *vm);
extern bool g_frame_drawn;   /* false: the last game_frame drew nothing (a room change), show nothing new */

/* draw.c */
void draw_init(VM *vm);
void draw_prefetch_room(VM *vm);
void draw_prefetch_also(VM *vm, int room);
void render_frame(VM *vm);
void draw_room_start(VM *vm, Room *r);
void draw_layer_loaded(RtLayer *L);
void draw_layers_step(VM *vm);
int draw_pages_loaded(void);
size_t draw_page_bytes(void);
extern size_t g_tex_budget, g_tex_soft_budget;
extern uint32_t g_tex_idle_frames;
extern unsigned g_tex_evictions;
void draw_initial_size(GameData *g, int *w, int *h);
extern int g_win_w, g_win_h;
extern bool g_fullscreen;
extern bool g_render_enabled;
extern void (*g_plat_window_size)(int w, int h);
extern void (*g_plat_fullscreen)(bool on);

enum {
	EV_CREATE = 0, EV_DESTROY = 1, EV_ALARM = 2, EV_STEP = 3, EV_COLLISION = 4,
	EV_KEYBOARD = 5, EV_MOUSE = 6, EV_OTHER = 7, EV_DRAW = 8, EV_KEYPRESS = 9,
	EV_KEYRELEASE = 10, EV_TRIGGER = 11, EV_CLEANUP = 12, EV_GESTURE = 13,
	EV_PRECREATE = 14,
};

uint64_t plat_time_us(void);

/* texture pack (pack.c) */
extern const char *g_pack_path;      /* set before data_load to use a pack */
uint8_t *page_pixels(GameData *gd, int page);
bool pack_write(GameData *gd, const char *path, bool (*progress)(int done, int total));   /* progress: false = stop */
bool pack_open(GameData *gd, const char *path, uint32_t datawin_size);
uint8_t *pack_read(GameData *gd, int atlas);

#endif
