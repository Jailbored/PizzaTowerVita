/* Level select boot (off by default; levelselect.txt in the Vita data folder turns it on,
 * --levelselect turns it on for the PC builds).
 *
 * Pizza Tower still ships an early debug menu, rm_levelselect / obj_levelselect, that lists
 * 9 levels and starts them with only part of the setup a level needs. This module:
 *  - boots into it: when the intro room starts it calls the game's scr_start_game(1, true),
 *    the same call the main menu makes for save slot 1, so the save is loaded before anything
 *    can be written, then points the fade at rm_levelselect instead of the hub;
 *  - gives the menu every normal level and boss, taken from the hub's own gates;
 *  - starts a level through a real obj_startgate: a gate is created under the player, given the
 *    level's key and first room, set up by its room start event, and entered by running its
 *    player collision event, so the level begins exactly as from the hub (collectibles reset,
 *    title card, music, return point). The menu's own start code is kept from running.
 * Nothing in the game data changes. */
#include "gm.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

bool g_lsel_enabled;

/* title: the title card the hub's gate for the level sets in its room creation code
 * (title_sprite, title_index, titlecard_index; music NULL = none). Levels without one get
 * the gate's defaults. */
typedef struct { const char *sprite; int index, card_index; const char *music; } LsTitle;
typedef struct { const char *name, *room, *key; const LsTitle *title; } LsLevel;

/* The Crumbling Tower of Pizza: tower_pizzafacehall's exit gate (spr_gate_exit) */
static const LsTitle t_exit = { "spr_titlecards_title2", 5, 15, NULL };
typedef struct { const char *name; LsLevel lv[5]; } LsWorld;

/* first rooms and keys as the hub's gates set them (tower_1..tower_5, obj_startgate Other_4) */
/* names: at most 13 characters, or they run into the menu's arrow icons */
static const LsWorld worlds[] = {
	{ "WORLD 1", { { "JOHN GUTTER", "entrance_1", "entrance" }, { "PIZZASCAPE", "medieval_1", "medieval" },
	               { "ANC. CHEESE", "ruin_1", "ruin" }, { "BLOODSAUCE", "dungeon_1", "dungeon" },
	               { "VS PEPPERMAN", "boss_pepperman", "b_pepperman" } } },
	{ "WORLD 2", { { "OREGANO", "badland_1", "badland" }, { "WASTEYARD", "graveyard_1", "graveyard" },
	               { "FUN FARM", "farm_2", "farm" }, { "FASTFOOD", "saloon_1", "saloon" },
	               { "VS VIGILANTE", "boss_vigilante", "b_vigilante" } } },
	{ "WORLD 3", { { "CRUST COVE", "plage_entrance", "plage" }, { "GNOME FOREST", "forest_1", "forest" },
	               { "DEEP-DISH 9", "space_1", "space" }, { "GOLF", "minigolf_1", "minigolf" },
	               { "VS THE NOISE", "boss_noise", "b_noise" } } },
	{ "WORLD 4", { { "THE PIG CITY", "street_intro", "street" }, { "OH SHIT!", "sewer_1", "sewer" },
	               { "PEPPIBOT", "industrial_1", "industrial" },
	               { "REFRIGERATOR", "freezer_1", "freezer" },
	               { "VS FAKE PEP", "boss_fakepep", "b_fakepep" } } },
	{ "WORLD 5", { { "PIZZASCARE", "chateau_1", "chateau" }, { "DON'T MAKE..", "kidsparty_1", "kidsparty" },
	               { "WAR", "war_1", "war" }, { "VS PIZZAFACE", "boss_pizzaface", "b_pizzaface" },
	               { "CRUMBLING", "tower_finalhallway", "exit", &t_exit } } },
};
#define NWORLDS ((int)(sizeof worlds / sizeof worlds[0]))

static int boot_state;          /* 0 waiting for the intro, 1 fade sent, 2 done */
static int32_t menu_id;         /* the obj_levelselect instance already given the lists */
static int menu_frames;         /* frames since then (the menu ignores input for 30, like its alarm) */
static int o_levelselect = -2, o_player, o_player1, o_startgate, o_fadeout, o_titlecard;
static int r_levelselect, r_intro;

static int room_index(GameData *gd, const char *name)
{
	for (int r = 0; r < gd->nrooms; r++)
		if (strcmp(gd->rooms[r].name, name) == 0)
			return r;
	return -1;
}

static void lookups(VM *vm)
{
	if (o_levelselect != -2)
		return;
	GameData *gd = vm->data;
	o_levelselect = data_find_object(gd, "obj_levelselect");
	o_player = data_find_object(gd, "obj_player");
	o_player1 = data_find_object(gd, "obj_player1");
	o_startgate = data_find_object(gd, "obj_startgate");
	o_fadeout = data_find_object(gd, "obj_fadeout");
	o_titlecard = data_find_object(gd, "obj_titlecard");
	r_levelselect = room_index(gd, "rm_levelselect");
	r_intro = room_index(gd, "Longintro");
	if (o_levelselect < 0 || o_player1 < 0 || o_startgate < 0 || r_levelselect < 0 || r_intro < 0) {
		fprintf(stderr, "[levelselect] this game data has no level select; off\n");
		g_lsel_enabled = false;
	}
}

/* The menu room is the game's leftover debug level select, which shows the Eggplant build logo
 * (spr_titleeggplant). It gets the retail logo (spr_title) instead, at the same top-left
 * corner, and the Eggplant build's version number under it is hidden. Also covers a
 * background layer or a placed instance showing the old logo. */
static void retail_logo(VM *vm)
{
	GameData *gd = vm->data;
	int egg = -1, retail = -1, version = -1;   /* version: the build number under the old logo */
	for (int i = 0; i < gd->nsprites; i++) {
		if (strcmp(gd->sprites[i].name, "spr_titleeggplant") == 0)
			egg = i;
		else if (strcmp(gd->sprites[i].name, "spr_title") == 0)
			retail = i;
		else if (strcmp(gd->sprites[i].name, "spr_version") == 0)
			version = i;
	}
	if (egg < 0 || retail < 0)
		return;
	const Sprite *e = &gd->sprites[egg], *r = &gd->sprites[retail];
	int n = 0;
	for (int k = 0; k < vm->nlayers; k++) {
		RtLayer *L = &vm->layers[k];
		for (int i = 0; i < L->nsprites; i++) {
			LayerSprite *ls = &L->sprites[i];
			if (version >= 0 && ls->sprite == version)
				ls->visible = false;
			if (ls->sprite != egg)
				continue;
			ls->x += (r->origin_x - e->origin_x) * ls->sx;
			ls->y += (r->origin_y - e->origin_y) * ls->sy;
			ls->sprite = retail;
			ls->index = 0;
			n++;
		}
		if (L->bg_sprite == egg) {
			L->bg_sprite = retail;
			n++;
		}
	}
	for (Instance *in = vm->instances; in; in = in->next_all)
		if (!in->destroyed && in->sprite_index == egg) {
			in->x += (r->origin_x - e->origin_x) * in->image_xscale;
			in->y += (r->origin_y - e->origin_y) * in->image_yscale;
			in->sprite_index = retail;
			in->image_index = 0;
			n++;
		}
	if (getenv("PT_LSEL_DEBUG")) {
		for (int k = 0; k < vm->nlayers; k++) {
			RtLayer *L = &vm->layers[k];
			for (int i = 0; i < L->nsprites; i++)
				fprintf(stderr, "[levelselect] layer %s: %s at %.0f,%.0f\n", L->name,
				        gd->sprites[L->sprites[i].sprite].name, L->sprites[i].x, L->sprites[i].y);
			if (L->bg_sprite >= 0)
				fprintf(stderr, "[levelselect] layer %s: background %s\n", L->name, gd->sprites[L->bg_sprite].name);
		}
	}
	fprintf(stderr, "[levelselect] retail logo: %d replaced\n", n);
}

static Instance *first_of(VM *vm, int obj)
{
	for (Instance *in = vm->instances; in; in = in->next_all)
		if (!in->destroyed && obj_is_child(vm, in->object_index, obj))
			return in;
	return NULL;
}

static void bcall(VM *vm, const char *fn, GMObject *self, int argc, RValue *args, RValue *ret)
{
	GMObject *os = vm->self;
	vm->self = self ? self : os;
	*ret = rv_undef();
	builtin_call(vm, builtin_lookup(fn), ret, argc, args);
	vm->self = os;
}

/* sets a variable of an instance; takes ownership of v */
static void vset(VM *vm, Instance *in, const char *var, RValue v)
{
	RValue args[3] = { rv_real(in->id), rv_str(var), v }, ret;
	bcall(vm, "variable_instance_set", NULL, 3, args, &ret);
	rv_release(args[1]);
	rv_release(args[2]);
	rv_release(ret);
}

static double vget_num(VM *vm, Instance *in, const char *var)
{
	RValue args[2] = { rv_real(in->id), rv_str(var) }, ret;
	bcall(vm, "variable_instance_get", NULL, 2, args, &ret);
	double d = rv_is_number(ret) ? rv_to_real(ret) : 0;
	rv_release(args[1]);
	rv_release(ret);
	return d;
}

static RValue vget(VM *vm, Instance *in, const char *var)
{
	RValue args[2] = { rv_real(in->id), rv_str(var) }, ret;
	bcall(vm, "variable_instance_get", NULL, 2, args, &ret);
	rv_release(args[1]);
	return ret;
}

static void give_lists(VM *vm, Instance *menu)
{
	GameData *gd = vm->data;
	GMArray *wa = arr_new(NWORLDS), *la = arr_new(NWORLDS);
	for (int w = 0; w < NWORLDS; w++) {
		arr_set(wa, w, rv_str(worlds[w].name));
		int n = 0;
		while (n < 5 && worlds[w].lv[n].name)
			n++;
		GMArray *lv = arr_new(n);
		for (int i = 0; i < n; i++) {
			const LsLevel *L = &worlds[w].lv[i];
			int r = room_index(gd, L->room);
			if (r < 0)
				fprintf(stderr, "[levelselect] no room %s\n", L->room);
			/* the menu's entry layout: display name, first room, level key */
			GMArray *e = arr_new(3);
			arr_set(e, 0, rv_str(L->name));
			arr_set(e, 1, rv_real(r));
			arr_set(e, 2, rv_str(L->key));
			arr_set(lv, i, rv_array(e));
		}
		arr_set(la, w, rv_array(lv));
	}
	vset(vm, menu, "world_array", rv_array(wa));
	vset(vm, menu, "level_array", rv_array(la));
	fprintf(stderr, "[levelselect] menu given %d worlds\n", NWORLDS);
}

/* starts a level the way the hub's gate does (see the top of the file) */
static void launch(VM *vm, const LsLevel *L)
{
	GameData *gd = vm->data;
	Instance *pl = first_of(vm, o_player1);
	int room = room_index(gd, L->room);
	if (!pl || room < 0) {
		fprintf(stderr, "[levelselect] cannot start %s\n", L->name);
		return;
	}
	RValue args[4] = { rv_real(pl->x), rv_real(pl->y), rv_real(0), rv_real(o_startgate) }, ret;
	bcall(vm, "instance_create_depth", NULL, 4, args, &ret);
	int32_t gid = (int32_t)rv_to_real(ret);
	rv_release(ret);
	Instance *gate = NULL;
	for (Instance *in = vm->instances; in; in = in->next_all)
		if (in->id == gid)
			gate = in;
	if (!gate) {
		fprintf(stderr, "[levelselect] gate not created\n");
		return;
	}
	vset(vm, gate, "targetRoom", rv_real(room));
	vset(vm, gate, "level", rv_str(L->key));
	GMObject *oo = vm->other;
	vm->other = (GMObject *)gate;
	event_perform(vm, gate, gate->object_index, EV_OTHER, 4);   /* room start: world, boss, save info */
	vm->other = oo;
	if (gate->destroyed) {
		fprintf(stderr, "[levelselect] gate removed itself (panic on?)\n");
		return;
	}
	vset(vm, gate, "level", rv_str(L->key));
	if (L->title) {
		int spr = -1;
		for (int i = 0; i < gd->nsprites; i++)
			if (gd->sprites[i].name && strcmp(gd->sprites[i].name, L->title->sprite) == 0) {
				spr = i;
				break;
			}
		if (spr >= 0)
			vset(vm, gate, "title_sprite", rv_real(spr));
		vset(vm, gate, "title_index", rv_real(L->title->index));
		vset(vm, gate, "titlecard_index", rv_real(L->title->card_index));
		vset(vm, gate, "title_music", L->title->music ? rv_str(L->title->music) : rv_real(-4));
	}
	gate->x = pl->x;   /* its room start snaps it to the floor; the entry test wants it on the player */
	gate->y = pl->y;
	inst_touch(gate);

	/* the entry conditions: up held, on the ground, a normal state, the spotlight */
	RValue ostate = vget(vm, pl, "state");
	double ogrounded = vget_num(vm, pl, "grounded"), okey = vget_num(vm, pl, "key_up");
	vset(vm, pl, "state", rv_real(0));
	vset(vm, pl, "grounded", rv_real(1));
	vset(vm, pl, "key_up", rv_real(1));
	vset(vm, pl, "spotlight", rv_real(1));
	vm->other = (GMObject *)pl;
	event_perform(vm, gate, gate->object_index, EV_COLLISION, o_player);
	vm->other = oo;
	/* the gate's first contact only starts the door animation (player state 98); when it ends,
	 * the gate's collision event (the gate stays under the player) brings the title card */
	bool started = vget_num(vm, pl, "state") == 98;
	if (!started) {
		fprintf(stderr, "[levelselect] the gate did not start %s\n", L->name);
		vset(vm, pl, "state", ostate);
		vset(vm, pl, "grounded", rv_real(ogrounded));
		vset(vm, pl, "key_up", rv_real(okey));
		RValue a = rv_undef(), r2;
		bcall(vm, "instance_destroy", (GMObject *)gate, 0, &a, &r2);
		rv_release(r2);
		return;
	}
	rv_release(ostate);
	fprintf(stderr, "[levelselect] starting %s (%s, %s)\n", L->name, L->key, L->room);
}

/* before the step event: boot redirect, the menu's lists, its own start code kept off */
void lsel_pre_step(VM *vm)
{
	if (!g_lsel_enabled)
		return;
	lookups(vm);
	if (!g_lsel_enabled)
		return;
	if (boot_state == 0 && vm->room == r_intro) {
		Instance *pl = first_of(vm, o_player);
		int code = data_find_code(vm->data, "gml_Script_scr_start_game");
		if (pl && code >= 0) {
			/* the main menu's call for save slot 1 with Peppino: loads the save, fades out */
			RValue a[2] = { rv_real(1), rv_bool(true) };
			RValue r = vm_run_code(vm, code, (GMObject *)pl, (GMObject *)pl, 2, a);
			rv_release(r);
			for (Instance *in = vm->instances; in; in = in->next_all)
				if (!in->destroyed && obj_is_child(vm, in->object_index, o_player)) {
					vset(vm, in, "targetRoom", rv_real(r_levelselect));
					vset(vm, in, "targetDoor", rv_str("A"));
				}
			fprintf(stderr, "[levelselect] save slot 1 loading, going to the level select\n");
		} else {
			fprintf(stderr, "[levelselect] intro without player or scr_start_game; off\n");
			g_lsel_enabled = false;
		}
		boot_state = 1;
	}
	if (vm->room != r_levelselect) {
		/* the menu is placed in the room, so it has the same id on every visit: forget it on
		 * leaving, or a menu entered again keeps the game's own (old) level list */
		menu_id = -1;
		return;
	}
	Instance *menu = first_of(vm, o_levelselect);
	if (!menu)
		return;
	if (menu->id != menu_id) {
		menu_id = menu->id;
		menu_frames = 0;
		give_lists(vm, menu);
		retail_logo(vm);
	}
	vset(vm, menu, "active", rv_bool(false));
}

/* after the step event: the menu's confirm press starts the selected level */
void lsel_post_step(VM *vm)
{
	if (!g_lsel_enabled || vm->room != r_levelselect)
		return;
	Instance *menu = first_of(vm, o_levelselect);
	if (!menu || menu->id != menu_id)
		return;
	/* the highlighted level's first room is read ahead (draw.c), so starting it does not
	 * stall on its pages */
	{
		static int last_sel = -1;
		int sw = (int)vget_num(vm, menu, "selected_world"), sl = (int)vget_num(vm, menu, "selected_level");
		if (menu_frames == 0)
			last_sel = -1;   /* entering the menu dropped what was read ahead before */
		int sel = sw * 8 + sl;
		if (sel != last_sel && sw >= 0 && sw < NWORLDS && sl >= 0 && sl < 5 && worlds[sw].lv[sl].name) {
			last_sel = sel;
			draw_prefetch_also(vm, room_index(vm->data, worlds[sw].lv[sl].room));
		}
	}
	if (++menu_frames < 30)
		return;
	if (vget_num(vm, menu, "key_jump2") == 0)
		return;
	if ((o_fadeout >= 0 && first_of(vm, o_fadeout)) || (o_titlecard >= 0 && first_of(vm, o_titlecard)))
		return;
	Instance *pl = first_of(vm, o_player1);
	if (pl && vget_num(vm, pl, "state") == 98)   /* already going in */
		return;
	int w = (int)vget_num(vm, menu, "selected_world"), l = (int)vget_num(vm, menu, "selected_level");
	if (w < 0 || w >= NWORLDS || l < 0 || l >= 5 || !worlds[w].lv[l].name)
		return;
	launch(vm, &worlds[w].lv[l]);
}

/* Temporary debug bind (the Vita's L button): Peppino <-> The Noise through the game's own
 * debug command "switch_char" (obj_debugcontroller's Create event defines it as a method:
 * with every obj_player, character = "P", ispeppino = !ispeppino, scr_characterspr()). The
 * debug controller is not in the release game's rooms, so its method is run here directly. */
void dbg_switch_char(VM *vm)
{
	static int code = -2;
	if (code == -2) {
		code = -1;
		const char *want = "gml_Script_anon_gml_Object_obj_debugcontroller_Create_0_1361_gml_Object_obj_debugcontroller_Create_0";
		for (int i = 0; i < vm->data->ncode; i++)
			if (vm->data->code[i].name && strcmp(vm->data->code[i].name, want) == 0)
				code = i;
		if (code < 0)
			vm_log("[debug] switch_char: the debug command's code was not found");
	}
	if (code < 0)
		return;
	RValue r = vm_run_code(vm, code, vm->global, vm->global, 0, NULL);
	rv_release(r);
	vm_log("[debug] switch_char (Peppino <-> The Noise)");
}
