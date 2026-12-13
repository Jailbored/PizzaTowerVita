/* Graphics backend used by the draw built-ins (draw.c).
 *
 * gfx_gl.c implements it with OpenGL 2.1 / GLSL 1.20 (PC) and is written to
 * map onto vitaGL later; gfx_null.c is the headless stand-in. Handles are
 * small positive integers; 0 means "none" (or the window for targets).
 */
#ifndef GFX_H
#define GFX_H

#include <stdbool.h>
#include <stdint.h>

typedef struct GfxVert {
	float x, y, u, v;
	uint32_t col;          /* bytes r, g, b, a */
} GfxVert;

enum { GFX_TRIANGLES, GFX_LINES };

bool gfx_init(void);
void gfx_shutdown(void);

/* textures (RGBA8) */
int gfx_tex_create(int w, int h, const void *rgba);
/* 8-bit paletted texture: 256 RGBA8 palette entries and w*h indices */
int gfx_tex_create_p8(int w, int h, const void *palette, const uint8_t *indices);
void gfx_tex_free(int tex);
/* writes whole rows of a paletted texture; `rows` (malloc'd, w * h indices) is handed over.
 * Pixels already drawn with must stay the same: the GPU may still be reading them. */
void gfx_tex_rows_p8(int tex, int y, int h, uint8_t *rows);
void gfx_end_frame(void);   /* once per presented frame (deferred frees) */
/* diagnostics: the native step in progress (read by the Vita watchdog), or NULL */
extern const char *volatile g_diag_where;
void gfx_tex_read(int tex, int x, int y, int w, int h, void *rgba);   /* render targets only */
void gfx_read_screen(int w, int h, void *rgba);                       /* window, top row first */

/* render targets: a texture that can be drawn into */
int gfx_target_create(int w, int h);
/* tex 0 = the window's back buffer of size w x h */
void gfx_set_target(int tex, int w, int h);
void gfx_set_viewport(int x, int y, int w, int h);
void gfx_set_projection(float left, float top, float right, float bottom);
void gfx_clear(uint32_t rgb, float alpha);

/* state */
void gfx_set_blend(bool enable, int src, int dst, int src_a, int dst_a);
void gfx_set_filter(bool linear);
int gfx_base_sampler(void);
void gfx_set_colormask(bool r, bool g, bool b, bool a);
void gfx_set_alphatest(bool enable, float ref);

/* drawing; tex 0 draws untextured (white) */
void gfx_draw(int tex, int prim, const GfxVert *v, int n);
void gfx_flush(void);

/* shaders: GameMaker shader sources compiled as-is */
int gfx_shader_create(const char *vs, const char *fs, char *log, int logsize);
void gfx_shader_use(int sh);      /* 0 = built-in default */
int gfx_shader_uniform(int sh, const char *name);
void gfx_uniform_f(int loc, int n, const float *v);
void gfx_uniform_farray(int loc, int count, const float *v);
void gfx_uniform_i(int loc, int n, const int *v);
void gfx_set_sampler(int loc, int tex);

/* blend factors (GameMaker's bm_* numbering) */
enum {
	BF_ZERO = 1, BF_ONE, BF_SRC_COLOR, BF_INV_SRC_COLOR, BF_SRC_ALPHA, BF_INV_SRC_ALPHA,
	BF_DEST_ALPHA, BF_INV_DEST_ALPHA, BF_DEST_COLOR, BF_INV_DEST_COLOR, BF_SRC_ALPHA_SAT,
};

/* drawing counts since the last reset (the [perf] log) */
typedef struct GfxStats {
	unsigned draws, verts, targets, clears, shader_sets;
	unsigned fills_deferred, fills_dropped, noops_skipped;   /* gfx_gl.c deferred fills */
	unsigned pal_hits, pal_misses;   /* gfx_gl.c palette-swap cache */
	unsigned swap_draws, swap_made;   /* gfx_gl.c swapped-palette draws, swapped palettes made */
	double pixels;
} GfxStats;
extern GfxStats g_gfx_stats;
extern int g_bench_mode;
extern int g_no_pend;   /* debug: no deferred fills or skipped no-op draws (PT_NO_PEND / nopend.txt) */
extern int g_no_palcache;   /* debug: no palette-swap cache (PT_NO_PALCACHE / nopalcache.txt) */
/* the shader's output depends only on its texture coordinate, uniforms and samplers
 * (Pizza Tower's palette swapper): large sprites drawn with it may be cached */
void gfx_shader_set_cacheable(int sh);
/* end of a frame's drawing: puts the window's deferred fill on screen */
void gfx_frame_done(void);
extern int g_draw_log;
extern bool g_gfx_drop_screen;

/* textures whose pixel buffer (malloc'd) is handed over: freed by the graphics layer once
 * uploaded, so the upload can happen later on the render thread without a copy. For the
 * P8 form the buffer is the 1024-byte palette followed by the indices. */
int gfx_tex_create_owned(int w, int h, void *rgba);
int gfx_tex_create_p8_owned(int w, int h, void *pal_then_indices);

/* ---- render thread (gfx_mt.c; window and Vita builds)
 * gfx_mt_start moves every GL call to a thread of its own: the gfx_* calls are recorded
 * and replayed there. thread_init runs first on that thread (PC: make the GL context
 * current), present shows a finished frame (it runs on the GL thread). Without
 * gfx_mt_start the calls go straight to GL. */
bool gfx_mt_start(void (*thread_init)(void), void (*present)(void));
void gfx_mt_set_present(void (*present)(void));   /* the present function without the thread */
bool gfx_mt_active(void);
void gfx_mt_stop(void);    /* everything recorded done, thread ended (PC exit) */
void gfx_mt_sync(void);    /* waits until everything recorded so far is done */
/* end of a frame: shows it (present + gfx_end_frame on the GL thread); with the render
 * thread on it waits only until the previous frame is shown (one frame in flight) */
void gfx_present(void);
extern int g_frames_ahead;   /* frames the game may run ahead of the screen (1-3, default 2) */
/* render thread time since the last call, ms: busy (replaying), presenting, idle */
void gfx_mt_stats(double *busy_ms, double *present_ms, double *idle_ms, unsigned *frames);

#endif
