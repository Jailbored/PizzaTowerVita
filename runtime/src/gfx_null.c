/* Headless graphics backend: accepts everything, draws nothing. */
#include "gfx.h"

#include <stdlib.h>
#include <string.h>

GfxStats g_gfx_stats;
int g_bench_mode;
int g_draw_log;
bool g_gfx_drop_screen;

static int next_handle = 1;

bool gfx_init(void) { return true; }
void gfx_shutdown(void) {}
int gfx_tex_create(int w, int h, const void *rgba) { (void)w; (void)h; (void)rgba; return next_handle++; }
int gfx_tex_create_p8(int w, int h, const void *pal, const uint8_t *idx) { (void)w; (void)h; (void)pal; (void)idx; return next_handle++; }
int gfx_tex_create_owned(int w, int h, void *rgba) { int t = gfx_tex_create(w, h, rgba); free(rgba); return t; }
int gfx_tex_create_p8_owned(int w, int h, void *buf)
{
	int t = gfx_tex_create_p8(w, h, buf, (const uint8_t *)buf + 1024);
	free(buf);
	return t;
}
void gfx_tex_free(int tex) { (void)tex; }
void gfx_tex_rows_p8(int tex, int y, int h, uint8_t *rows) { (void)tex; (void)y; (void)h; free(rows); }
void gfx_end_frame(void) {}
void gfx_tex_read(int tex, int x, int y, int w, int h, void *rgba)
{
	(void)tex; (void)x; (void)y;
	memset(rgba, 0, (size_t)w * h * 4);
}
int gfx_target_create(int w, int h) { (void)w; (void)h; return next_handle++; }
void gfx_set_target(int tex, int w, int h) { (void)tex; (void)w; (void)h; }
void gfx_set_viewport(int x, int y, int w, int h) { (void)x; (void)y; (void)w; (void)h; }
void gfx_set_projection(float l, float t, float r, float b) { (void)l; (void)t; (void)r; (void)b; }
void gfx_clear(uint32_t rgb, float alpha) { (void)rgb; (void)alpha; }
void gfx_set_blend(bool e, int s, int d, int sa, int da) { (void)e; (void)s; (void)d; (void)sa; (void)da; }
void gfx_set_filter(bool linear) { (void)linear; }
int gfx_base_sampler(void) { return -1; }
void gfx_set_colormask(bool r, bool g, bool b, bool a) { (void)r; (void)g; (void)b; (void)a; }
void gfx_set_alphatest(bool enable, float ref) { (void)enable; (void)ref; }
void gfx_draw(int tex, int prim, const GfxVert *v, int n) { (void)tex; (void)prim; (void)v; (void)n; }
void gfx_flush(void) {}
int gfx_shader_create(const char *vs, const char *fs, char *log, int logsize)
{
	(void)vs; (void)fs;
	if (logsize > 0)
		log[0] = 0;
	return next_handle++;
}
void gfx_shader_use(int sh) { (void)sh; }
int gfx_shader_uniform(int sh, const char *name) { (void)sh; (void)name; return -1; }
void gfx_uniform_f(int loc, int n, const float *v) { (void)loc; (void)n; (void)v; }
void gfx_uniform_farray(int loc, int count, const float *v) { (void)loc; (void)count; (void)v; }
void gfx_uniform_i(int loc, int n, const int *v) { (void)loc; (void)n; (void)v; }
void gfx_set_sampler(int loc, int tex) { (void)loc; (void)tex; }
void gfx_read_screen(int w, int h, void *rgba) { memset(rgba, 0, (size_t)w * h * 4); }

int g_no_pend;
int g_no_palcache;
int g_no_palswap;
int g_palswap_why;
void gfx_shader_set_cacheable(int sh) { (void)sh; }
void gfx_frame_done(void) {}
