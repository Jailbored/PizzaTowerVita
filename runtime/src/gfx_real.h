/* The GL backend's own names (gfx_gl.c), used by the render-thread layer (gfx_mt.c).
 *
 * gfx_gl.c includes this before gfx.h, so its gfx_* functions are compiled as rgfx_*;
 * gfx_mt.c provides the gfx_* names the rest of the runtime calls. With the render thread
 * on, gfx_mt.c records each call and the thread replays it through these functions;
 * with it off, it calls them straight away. Only the render thread (or, with it off, the
 * game thread) ever calls an rgfx_* function.
 */
#ifndef GFX_REAL_H
#define GFX_REAL_H

#ifdef GFX_REAL_RENAME
#define gfx_init rgfx_init
#define gfx_shutdown rgfx_shutdown
#define gfx_tex_create rgfx_tex_create
#define gfx_tex_create_p8 rgfx_tex_create_p8
#define gfx_tex_free rgfx_tex_free
#define gfx_tex_rows_p8 rgfx_tex_rows_p8
#define gfx_end_frame rgfx_end_frame
#define gfx_tex_read rgfx_tex_read
#define gfx_read_screen rgfx_read_screen
#define gfx_target_create rgfx_target_create
#define gfx_set_target rgfx_set_target
#define gfx_set_viewport rgfx_set_viewport
#define gfx_set_projection rgfx_set_projection
#define gfx_clear rgfx_clear
#define gfx_set_blend rgfx_set_blend
#define gfx_set_filter rgfx_set_filter
#define gfx_base_sampler rgfx_base_sampler
#define gfx_set_colormask rgfx_set_colormask
#define gfx_set_alphatest rgfx_set_alphatest
#define gfx_draw rgfx_draw
#define gfx_flush rgfx_flush
#define gfx_shader_create rgfx_shader_create
#define gfx_shader_use rgfx_shader_use
#define gfx_shader_uniform rgfx_shader_uniform
#define gfx_uniform_f rgfx_uniform_f
#define gfx_uniform_farray rgfx_uniform_farray
#define gfx_uniform_i rgfx_uniform_i
#define gfx_set_sampler rgfx_set_sampler
#define gfx_shader_set_cacheable rgfx_shader_set_cacheable
#define gfx_frame_done rgfx_frame_done
#else
#include <stdbool.h>
#include <stdint.h>
#include "gfx.h"
bool rgfx_init(void);
void rgfx_shutdown(void);
int rgfx_tex_create(int w, int h, const void *rgba);
int rgfx_tex_create_p8(int w, int h, const void *palette, const uint8_t *indices);
void rgfx_tex_free(int tex);
void rgfx_tex_rows_p8(int tex, int y, int h, uint8_t *rows);
void rgfx_end_frame(void);
void rgfx_tex_read(int tex, int x, int y, int w, int h, void *rgba);
void rgfx_read_screen(int w, int h, void *rgba);
int rgfx_target_create(int w, int h);
void rgfx_set_target(int tex, int w, int h);
void rgfx_set_viewport(int x, int y, int w, int h);
void rgfx_set_projection(float left, float top, float right, float bottom);
void rgfx_clear(uint32_t rgb, float alpha);
void rgfx_set_blend(bool enable, int src, int dst, int src_a, int dst_a);
void rgfx_set_filter(bool linear);
int rgfx_base_sampler(void);
void rgfx_set_colormask(bool r, bool g, bool b, bool a);
void rgfx_set_alphatest(bool enable, float ref);
void rgfx_draw(int tex, int prim, const GfxVert *v, int n);
void rgfx_flush(void);
int rgfx_shader_create(const char *vs, const char *fs, char *log, int logsize);
void rgfx_shader_use(int sh);
int rgfx_shader_uniform(int sh, const char *name);
void rgfx_uniform_f(int loc, int n, const float *v);
void rgfx_uniform_farray(int loc, int count, const float *v);
void rgfx_uniform_i(int loc, int n, const int *v);
void rgfx_set_sampler(int loc, int tex);
void rgfx_shader_set_cacheable(int sh);
void rgfx_frame_done(void);
#endif

/* gfx_gl.c extras (not renamed) */
int gfx_gl_base_sampler_of(int sh);   /* gm_BaseTexture's location in shader sh */
extern volatile int g_gfx_rt;         /* the render thread is running: no profiler hooks from gfx_gl.c */

#endif
