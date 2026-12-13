/* Built-in variables (x, y, sprite_index, room, view_camera, ...). */
#include "gm.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

enum {
	BV_X, BV_Y, BV_XSTART, BV_YSTART, BV_XPREVIOUS, BV_YPREVIOUS,
	BV_HSPEED, BV_VSPEED, BV_SPEED, BV_DIRECTION, BV_FRICTION, BV_GRAVITY, BV_GRAVITY_DIRECTION,
	BV_SPRITE_INDEX, BV_IMAGE_INDEX, BV_IMAGE_SPEED, BV_IMAGE_XSCALE, BV_IMAGE_YSCALE,
	BV_IMAGE_ANGLE, BV_IMAGE_ALPHA, BV_IMAGE_BLEND, BV_IMAGE_NUMBER, BV_MASK_INDEX,
	BV_DEPTH, BV_LAYER, BV_VISIBLE, BV_PERSISTENT, BV_SOLID, BV_ID, BV_OBJECT_INDEX, BV_ALARM,
	BV_SPRITE_WIDTH, BV_SPRITE_HEIGHT, BV_SPRITE_XOFFSET, BV_SPRITE_YOFFSET,
	BV_BBOX_LEFT, BV_BBOX_RIGHT, BV_BBOX_TOP, BV_BBOX_BOTTOM,
	/* global */
	BV_ROOM, BV_ROOM_SPEED, BV_ROOM_WIDTH, BV_ROOM_HEIGHT, BV_VIEW_CAMERA, BV_VIEW_VISIBLE,
	BV_VIEW_ENABLED, BV_UNDEFINED, BV_APPLICATION_SURFACE, BV_CURRENT_TIME, BV_KEYBOARD_KEY,
	BV_KEYBOARD_STRING, BV_EVENT_TYPE, BV_EVENT_NUMBER, BV_ASYNC_LOAD, BV_WORKING_DIRECTORY,
	BV_MOUSE_X, BV_MOUSE_Y, BV_DELTA_TIME, BV_INSTANCE_COUNT, BV_BROWSER_WIDTH, BV_BROWSER_HEIGHT,
	BV_FPS, BV_FPS_REAL, BV_ROOM_FIRST, BV_ROOM_LAST, BV_OS_TYPE, BV_GAME_SAVE_ID,
	BV_COUNT
};

#define FIRST_GLOBAL BV_ROOM

static const char *names[BV_COUNT] = {
	"x", "y", "xstart", "ystart", "xprevious", "yprevious",
	"hspeed", "vspeed", "speed", "direction", "friction", "gravity", "gravity_direction",
	"sprite_index", "image_index", "image_speed", "image_xscale", "image_yscale",
	"image_angle", "image_alpha", "image_blend", "image_number", "mask_index",
	"depth", "layer", "visible", "persistent", "solid", "id", "object_index", "alarm",
	"sprite_width", "sprite_height", "sprite_xoffset", "sprite_yoffset",
	"bbox_left", "bbox_right", "bbox_top", "bbox_bottom",
	"room", "room_speed", "room_width", "room_height", "view_camera", "view_visible",
	"view_enabled", "undefined", "application_surface", "current_time", "keyboard_key",
	"keyboard_string", "event_type", "event_number", "async_load", "working_directory",
	"mouse_x", "mouse_y", "delta_time", "instance_count", "browser_width", "browser_height",
	"fps", "fps_real", "room_first", "room_last", "os_type", "game_save_id",
};

/* view state shared with the camera built-ins */
int32_t g_view_camera[8] = { -1, -1, -1, -1, -1, -1, -1, -1 };
bool g_view_visible[8];
bool g_view_enabled;
int32_t g_keyboard_key;
int32_t g_async_load = -1;
double g_mouse_x, g_mouse_y;
char g_keyboard_string[256];
const char *g_working_directory = "./";
uint64_t g_start_ms;

int bvar_lookup(const char *name)
{
	for (int i = 0; i < BV_COUNT; i++)
		if (strcmp(names[i], name) == 0)
			return i;
	return -1;
}

bool bvar_is_array(int b)
{
	return b == BV_ALARM || b == BV_VIEW_CAMERA || b == BV_VIEW_VISIBLE;
}

static uint64_t now_ms(void)
{
	return plat_time_us() / 1000;
}

static Sprite *inst_sprite(VM *vm, Instance *in)
{
	if (in->sprite_index < 0 || in->sprite_index >= vm->data->nsprites)
		return NULL;
	return &vm->data->sprites[in->sprite_index];
}

bool bvar_get(VM *vm, GMObject *target, int b, int index, RValue *out)
{
	if (b >= FIRST_GLOBAL) {
		switch (b) {
		case BV_ROOM: *out = rv_real(vm->room); return true;
		case BV_ROOM_SPEED: *out = rv_real(vm->room_speed); return true;
		case BV_ROOM_WIDTH: *out = rv_real(vm->room_width); return true;
		case BV_ROOM_HEIGHT: *out = rv_real(vm->room_height); return true;
		case BV_VIEW_CAMERA: *out = rv_real(index >= 0 && index < 8 ? g_view_camera[index] : g_view_camera[0]); return true;
		case BV_VIEW_VISIBLE: *out = rv_bool(index >= 0 && index < 8 ? g_view_visible[index] : g_view_visible[0]); return true;
		case BV_VIEW_ENABLED: *out = rv_bool(g_view_enabled); return true;
		case BV_UNDEFINED: *out = rv_undef(); return true;
		case BV_APPLICATION_SURFACE: *out = rv_real(0); return true;
		case BV_CURRENT_TIME:
			if (!g_start_ms)
				g_start_ms = now_ms();
			*out = rv_real((double)(now_ms() - g_start_ms));
#ifndef PT_VITA
			{   /* tests: time counted in frames, so that runs can be compared */
				static int by_frame = -1;
				if (by_frame < 0)
					by_frame = getenv("PT_FRAME_TIME") != NULL;
				if (by_frame) {
					/* the clock still moves on after many reads in one frame: the game's
					 * scr_sleep waits for it in a loop */
					static long long at = -1;
					static int reads;
					if (at != vm->frame)
						at = vm->frame, reads = 0;
					*out = rv_real(floor((double)vm->frame * 1000 / 60) + reads++ / 1000);
				}
			}
#endif
			return true;
		case BV_KEYBOARD_KEY: *out = rv_real(g_keyboard_key); return true;
		case BV_KEYBOARD_STRING: *out = rv_str(g_keyboard_string); return true;
		case BV_EVENT_TYPE: *out = rv_real(vm->event_type); return true;
		case BV_EVENT_NUMBER: *out = rv_real(vm->event_number); return true;
		case BV_ASYNC_LOAD: *out = rv_real(g_async_load); return true;
		case BV_WORKING_DIRECTORY: *out = rv_str(g_working_directory); return true;
		case BV_MOUSE_X: *out = rv_real(g_mouse_x); return true;
		case BV_MOUSE_Y: *out = rv_real(g_mouse_y); return true;
		case BV_DELTA_TIME: *out = rv_real(1000000.0 / vm->room_speed); return true;
		case BV_INSTANCE_COUNT: *out = rv_real(vm->ninstances); return true;
		case BV_BROWSER_WIDTH: *out = rv_real(vm->data->win_w); return true;
		case BV_BROWSER_HEIGHT: *out = rv_real(vm->data->win_h); return true;
		case BV_FPS: case BV_FPS_REAL: *out = rv_real(vm->room_speed); return true;
		case BV_ROOM_FIRST: *out = rv_real(vm->data->nroom_order ? vm->data->room_order[0] : 0); return true;
		case BV_ROOM_LAST: *out = rv_real(vm->data->nroom_order ? vm->data->room_order[vm->data->nroom_order - 1] : 0); return true;
		case BV_OS_TYPE: *out = rv_real(0); return true;   /* os_windows */
		case BV_GAME_SAVE_ID: *out = rv_str(""); return true;
		}
		return false;
	}
	if (!target || target->type != OBJ_INSTANCE)
		return false;
	Instance *in = (Instance *)target;
	double l, t, r, bb;
	Sprite *s;
	switch (b) {
	case BV_X: *out = rv_real(in->x); return true;
	case BV_Y: *out = rv_real(in->y); return true;
	case BV_XSTART: *out = rv_real(in->xstart); return true;
	case BV_YSTART: *out = rv_real(in->ystart); return true;
	case BV_XPREVIOUS: *out = rv_real(in->xprevious); return true;
	case BV_YPREVIOUS: *out = rv_real(in->yprevious); return true;
	case BV_HSPEED: *out = rv_real(in->hspeed); return true;
	case BV_VSPEED: *out = rv_real(in->vspeed); return true;
	case BV_SPEED: *out = rv_real(in->speed); return true;
	case BV_DIRECTION: *out = rv_real(in->direction); return true;
	case BV_FRICTION: *out = rv_real(in->friction); return true;
	case BV_GRAVITY: *out = rv_real(in->gravity); return true;
	case BV_GRAVITY_DIRECTION: *out = rv_real(in->gravity_direction); return true;
	case BV_SPRITE_INDEX: *out = rv_real(in->sprite_index); return true;
	case BV_IMAGE_INDEX: *out = rv_real(in->image_index); return true;
	case BV_IMAGE_SPEED: *out = rv_real(in->image_speed); return true;
	case BV_IMAGE_XSCALE: *out = rv_real(in->image_xscale); return true;
	case BV_IMAGE_YSCALE: *out = rv_real(in->image_yscale); return true;
	case BV_IMAGE_ANGLE: *out = rv_real(in->image_angle); return true;
	case BV_IMAGE_ALPHA: *out = rv_real(in->image_alpha); return true;
	case BV_IMAGE_BLEND: *out = rv_real(in->image_blend); return true;
	case BV_IMAGE_NUMBER: s = inst_sprite(vm, in); *out = rv_real(s ? s->nframes : 0); return true;
	case BV_MASK_INDEX: *out = rv_real(in->mask_index); return true;
	case BV_DEPTH: *out = rv_real(in->depth); return true;
	case BV_LAYER: *out = rv_real(in->layer); return true;
	case BV_VISIBLE: *out = rv_bool(in->visible); return true;
	case BV_PERSISTENT: *out = rv_bool(in->persistent); return true;
	case BV_SOLID: *out = rv_bool(in->solid); return true;
	case BV_ID: *out = rv_real(in->id); return true;
	case BV_OBJECT_INDEX: *out = rv_real(in->object_index); return true;
	case BV_ALARM: *out = rv_real(index >= 0 && index < MAX_ALARMS ? in->alarm[index] : -1); return true;
	case BV_SPRITE_WIDTH: s = inst_sprite(vm, in); *out = rv_real(s ? s->width * in->image_xscale : 0); return true;
	case BV_SPRITE_HEIGHT: s = inst_sprite(vm, in); *out = rv_real(s ? s->height * in->image_yscale : 0); return true;
	case BV_SPRITE_XOFFSET: s = inst_sprite(vm, in); *out = rv_real(s ? s->origin_x : 0); return true;
	case BV_SPRITE_YOFFSET: s = inst_sprite(vm, in); *out = rv_real(s ? s->origin_y : 0); return true;
	case BV_BBOX_LEFT: inst_bbox(vm, in, &l, &t, &r, &bb); *out = rv_real(floor(l)); return true;
	case BV_BBOX_RIGHT: inst_bbox(vm, in, &l, &t, &r, &bb); *out = rv_real(ceil(r) - 1); return true;
	case BV_BBOX_TOP: inst_bbox(vm, in, &l, &t, &r, &bb); *out = rv_real(floor(t)); return true;
	case BV_BBOX_BOTTOM: inst_bbox(vm, in, &l, &t, &r, &bb); *out = rv_real(ceil(bb) - 1); return true;
	}
	return false;
}

static void sync_speed_from_hv(Instance *in)
{
	in->speed = sqrt(in->hspeed * in->hspeed + in->vspeed * in->vspeed);
	if (in->hspeed != 0 || in->vspeed != 0)
		in->direction = fmod(atan2(-in->vspeed, in->hspeed) * 180 / M_PI + 360, 360);
}

static void sync_hv_from_speed(Instance *in)
{
	in->hspeed = in->speed * cos(in->direction * M_PI / 180);
	in->vspeed = -in->speed * sin(in->direction * M_PI / 180);
}

bool bvar_set(VM *vm, GMObject *target, int b, int index, RValue v)
{
	if (b >= FIRST_GLOBAL) {
		bool handled = true;
		switch (b) {
		case BV_ROOM: room_goto(vm, (int)rv_to_int(v)); break;
		case BV_ROOM_SPEED: vm->room_speed = (int)rv_to_int(v); break;
		case BV_ROOM_WIDTH: vm->room_width = (int)rv_to_int(v); break;
		case BV_ROOM_HEIGHT: vm->room_height = (int)rv_to_int(v); break;
		case BV_VIEW_CAMERA: if (index < 0) index = 0; if (index < 8) g_view_camera[index] = (int32_t)rv_to_int(v); break;
		case BV_VIEW_VISIBLE: if (index < 0) index = 0; if (index < 8) g_view_visible[index] = rv_to_bool(v); break;
		case BV_VIEW_ENABLED: g_view_enabled = rv_to_bool(v); break;
		case BV_KEYBOARD_KEY: g_keyboard_key = (int32_t)rv_to_int(v); break;
		case BV_KEYBOARD_STRING:
			if (v.kind == VT_STRING) {
				strncpy(g_keyboard_string, v.s->text, sizeof(g_keyboard_string) - 1);
			}
			break;
		default: handled = false; break;
		}
		rv_release(v);
		return handled;
	}
	if (!target || target->type != OBJ_INSTANCE)
		return false;
	Instance *in = (Instance *)target;
	double d = rv_to_real(v);
	bool handled = true;
	switch (b) {
	case BV_X: in->x = d; inst_touch(in); break;
	case BV_Y: in->y = d; inst_touch(in); break;
	case BV_XSTART: in->xstart = d; break;
	case BV_YSTART: in->ystart = d; break;
	case BV_XPREVIOUS: in->xprevious = d; break;
	case BV_YPREVIOUS: in->yprevious = d; break;
	case BV_HSPEED: in->hspeed = d; sync_speed_from_hv(in); break;
	case BV_VSPEED: in->vspeed = d; sync_speed_from_hv(in); break;
	case BV_SPEED: in->speed = d; sync_hv_from_speed(in); break;
	case BV_DIRECTION: in->direction = fmod(fmod(d, 360) + 360, 360); sync_hv_from_speed(in); break;
	case BV_FRICTION: in->friction = d; break;
	case BV_GRAVITY: in->gravity = d; break;
	case BV_GRAVITY_DIRECTION: in->gravity_direction = d; break;
	case BV_SPRITE_INDEX:
		if ((int)rv_to_int(v) != in->sprite_index) {
			in->sprite_index = (int)rv_to_int(v);
			inst_touch(in);
		}
		break;
	case BV_IMAGE_INDEX: in->image_index = d; break;
	case BV_IMAGE_SPEED: in->image_speed = d; break;
	case BV_IMAGE_XSCALE: in->image_xscale = d; inst_touch(in); break;
	case BV_IMAGE_YSCALE: in->image_yscale = d; inst_touch(in); break;
	case BV_IMAGE_ANGLE: in->image_angle = d; inst_touch(in); break;
	case BV_IMAGE_ALPHA: in->image_alpha = d; break;
	case BV_IMAGE_BLEND: in->image_blend = (uint32_t)rv_to_int(v); break;
	case BV_MASK_INDEX: in->mask_index = (int)rv_to_int(v); inst_touch(in); break;
	case BV_DEPTH: in->depth = d; in->layer = -1; break;
	case BV_LAYER: {
		in->layer = (int)rv_to_int(v);
		RtLayer *L = layer_find(vm, in->layer);
		if (L)
			in->depth = L->depth;
		break;
	}
	case BV_VISIBLE: in->visible = rv_to_bool(v); break;
	case BV_PERSISTENT: in->persistent = rv_to_bool(v); break;
	case BV_SOLID: in->solid = rv_to_bool(v); break;
	case BV_ALARM:
		if (index < 0) index = 0;
		if (index < MAX_ALARMS) in->alarm[index] = (int)rv_to_int(v);
		break;
	default: handled = false; break;   /* read-only: id, object_index, bbox, ... */
	}
	if (handled)
		rv_release(v);
	return handled;
}
