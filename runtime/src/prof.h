/* Frame profiler: time per frame stage, self time per game script and builtin, and the
 * GL draw / swap time. Off unless g_prof_on (PT_PROFILE=1 on the PC, a file named
 * "profile" in ux0:data/PizzaTower/ on the Vita); then a report goes to stderr every
 * g_prof_interval frames. */
#ifndef PT_PROF_H
#define PT_PROF_H

#include <stdbool.h>
#include <stdint.h>

enum {
	PS_BEGIN_STEP, PS_ALARMS, PS_STEP, PS_MOTION, PS_COLLISION, PS_END_STEP,
	PS_ANIMATE, PS_DRAW, PS_REAP, PS_ROOM_CHANGE, PS_OUTSIDE,
	PS_COUNT
};

extern bool g_prof_on;
extern int g_prof_interval;
extern int g_prof_duty;   /* profile one window in this many */
/* sampling mode: the game thread only notes where it is (plain stores), a thread on another
 * core samples that every ~200 us; same report from sample shares ("profsample" file on the
 * Vita, PT_PROFILE_SAMPLE=1 on the PC). prof_sample_start sets g_prof_on and starts it. */
extern bool g_prof_sample;
extern bool g_prof_col;   /* collision time by caller and target (two clock reads per call) */
void prof_sample_start(void);

/* stage boundaries inside game_frame; PS_OUTSIDE covers the rest of the loop (swap etc.) */
void prof_stage(int stage);
/* called once per frame by the frontend, after presenting; prints the report when due */
void prof_frame_end(void);

/* script (code entry) and builtin calls; ids: code index, or PROF_BUILTIN + builtin index */
#define PROF_BUILTIN 0x100000
void prof_enter(int id);
void prof_leave(void);

/* GL submission time (gfx_flush) and present time, counted separately */
void prof_gfx_begin(void);
void prof_gfx_end(int verts);
void prof_swap_begin(void);
void prof_swap_end(void);

/* collision work (collision.c bumps these only while g_prof_on): instances looked at by
 * collide_at / collide_all_at, how many of those overlapped by bounding box, and how many
 * pixel positions the precise overlap test checked */
extern uint64_t g_prof_col_calls, g_prof_col_cand, g_prof_col_bbox, g_prof_col_pix;

/* named runtime zones (their time is not charged to the calling script) */
enum { PZ_DRAWLIST, PZ_LAYERS, PZ_L_BG, PZ_L_TILE, PZ_L_ASSET, PZ_FLUSH, PZ_GLSTATE, PZ_FL_PEND, PZ_FL_SETUP, PZ_COL, PZ_COL_CAND, PZ_COL_TEST, PZ_PERFLOG, PZ_COL_DRAIN, PZ_COUNT };
/* sampling mode only (no cost otherwise): PZ_FLUSH and PZ_GLSTATE */
#define PROF_SZONE_BEGIN(z) do { if (g_prof_sample) prof_zone_begin(z); } while (0)
#define PROF_SZONE_END(z) do { if (g_prof_sample) prof_zone_end(z); } while (0)
void prof_zone_begin(int z);
/* collision calls by calling script and target (sampling profiler): begin returns a token
 * for end; key is the target object, -3 all, -2 an instance id, -4 anything else */
uint64_t prof_col_begin(void);
void prof_col_end(uint64_t token, int key);
void prof_zone_end(int z);

#endif
