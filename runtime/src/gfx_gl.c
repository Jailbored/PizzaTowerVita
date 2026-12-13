/* OpenGL 2.1 backend (PC; with PT_VITA the same code runs on vitaGL). Everything goes through one batched vertex stream;
 * any state change flushes it. Render targets are textures with an FBO.
 *
 * Render targets are drawn upside down (y = 0 at the bottom of GL's image) so
 * that row 0 of every texture is the top of the picture, the way GameMaker's
 * shaders expect it. Only the window itself uses the normal orientation.
 */
#define GFX_REAL_RENAME   /* compiled as rgfx_*: gfx_mt.c owns the gfx_* names */
#include "gfx_real.h"
#include "gfx.h"
#include "prof.h"
/* with the render thread on, these functions run on it: the profiler hooks, which describe
 * the game thread, stay off */
#undef PROF_SZONE_BEGIN
#undef PROF_SZONE_END
#define PROF_SZONE_BEGIN(z) do { if (g_prof_sample && !g_gfx_rt) prof_zone_begin(z); } while (0)
#define PROF_SZONE_END(z) do { if (g_prof_sample && !g_gfx_rt) prof_zone_end(z); } while (0)

#ifdef PT_VITA
#include <vitaGL.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/sysmem.h>
#define APIENTRY
#define GL_GETPROC(name) vglGetProcAddress(name)
#else
#include <SDL.h>
#include <SDL_opengl.h>
#define GL_GETPROC(name) SDL_GL_GetProcAddress(name)
#endif
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include <string.h>

/* ------------------------------------------------------------ GL loader */

#define GL_FUNCS \
	X(void, GenTextures, (GLsizei, GLuint *)) \
	X(void, DeleteTextures, (GLsizei, const GLuint *)) \
	X(void, BindTexture, (GLenum, GLuint)) \
	X(void, TexImage2D, (GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void *)) \
	X(void, TexParameteri, (GLenum, GLenum, GLint)) \
	X(void, Viewport, (GLint, GLint, GLsizei, GLsizei)) \
	X(void, ClearColor, (GLfloat, GLfloat, GLfloat, GLfloat)) \
	X(void, Clear, (GLbitfield)) \
	X(void, Scissor, (GLint, GLint, GLsizei, GLsizei)) \
	X(void, Enable, (GLenum)) \
	X(void, Disable, (GLenum)) \
	X(void, BlendFunc, (GLenum, GLenum)) \
	X(void, BlendFuncSeparate, (GLenum, GLenum, GLenum, GLenum)) \
	X(void, ColorMask, (GLboolean, GLboolean, GLboolean, GLboolean)) \
	X(void, DrawArrays, (GLenum, GLint, GLsizei)) \
	X(void, ReadPixels, (GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void *)) \
	X(void, PixelStorei, (GLenum, GLint)) \
	X(void, ActiveTexture, (GLenum)) \
	X(GLuint, CreateShader, (GLenum)) \
	X(void, ShaderSource, (GLuint, GLsizei, const GLchar *const *, const GLint *)) \
	X(void, CompileShader, (GLuint)) \
	X(void, GetShaderiv, (GLuint, GLenum, GLint *)) \
	X(void, GetShaderInfoLog, (GLuint, GLsizei, GLsizei *, GLchar *)) \
	X(void, DeleteShader, (GLuint)) \
	X(GLuint, CreateProgram, (void)) \
	X(void, AttachShader, (GLuint, GLuint)) \
	X(void, BindAttribLocation, (GLuint, GLuint, const GLchar *)) \
	X(void, LinkProgram, (GLuint)) \
	X(void, GetProgramiv, (GLuint, GLenum, GLint *)) \
	X(void, GetProgramInfoLog, (GLuint, GLsizei, GLsizei *, GLchar *)) \
	X(void, UseProgram, (GLuint)) \
	X(GLint, GetUniformLocation, (GLuint, const GLchar *)) \
	X(void, Uniform1fv, (GLint, GLsizei, const GLfloat *)) \
	X(void, Uniform2fv, (GLint, GLsizei, const GLfloat *)) \
	X(void, Uniform3fv, (GLint, GLsizei, const GLfloat *)) \
	X(void, Uniform4fv, (GLint, GLsizei, const GLfloat *)) \
	X(void, Uniform1iv, (GLint, GLsizei, const GLint *)) \
	X(void, Uniform2iv, (GLint, GLsizei, const GLint *)) \
	X(void, Uniform3iv, (GLint, GLsizei, const GLint *)) \
	X(void, Uniform4iv, (GLint, GLsizei, const GLint *)) \
	X(void, Uniform1i, (GLint, GLint)) \
	X(void, Uniform1f, (GLint, GLfloat)) \
	X(void, UniformMatrix4fv, (GLint, GLsizei, GLboolean, const GLfloat *)) \
	X(void, VertexAttribPointer, (GLuint, GLint, GLenum, GLboolean, GLsizei, const void *)) \
	X(void, EnableVertexAttribArray, (GLuint)) \
	X(void, GenBuffers, (GLsizei, GLuint *)) \
	X(void, BindBuffer, (GLenum, GLuint)) \
	X(void, BufferData, (GLenum, GLsizeiptr, const void *, GLenum)) \
	X(void, GenFramebuffers, (GLsizei, GLuint *)) \
	X(void, DeleteFramebuffers, (GLsizei, const GLuint *)) \
	X(void, BindFramebuffer, (GLenum, GLuint)) \
	X(void, FramebufferTexture2D, (GLenum, GLenum, GLenum, GLuint, GLint)) \
	X(GLenum, CheckFramebufferStatus, (GLenum))

#define X(ret, name, args) static ret (APIENTRY *pgl##name) args;
GL_FUNCS
#undef X

static bool load_gl(void)
{
	bool ok = true;
#define X(ret, name, args) \
	pgl##name = (ret (APIENTRY *) args)GL_GETPROC("gl" #name); \
	if (!pgl##name) { fprintf(stderr, "[gfx] missing gl" #name "\n"); ok = false; }
	GL_FUNCS
#undef X
	return ok;
}

/* ------------------------------------------------------------- state */

typedef struct {
	GLuint tex, fbo;
	int w, h;
	int filter;          /* -1 unknown, 0 nearest, 1 linear */
	bool used;
	void *pal;           /* Vita P8 textures: the palette this texture owns */
	/* texel access for the palette swap (palswap_try): the GPU copy's data on the Vita,
	 * a CPU copy of small RGBA textures, and of P8 pages on the PC */
	void *gdata;
	uint32_t *small_rgba;
	uint8_t *pc_idx;
	uint32_t *pc_pal;
	bool alias;          /* a page drawn with a swapped palette (palswap_try) */
} Tex;

#define MAX_TEX 16384
static Tex texs[MAX_TEX];

typedef struct {
	GLuint prog;
	GLint u_mat, u_tex, u_atest, u_aref;
	unsigned mat_stamp;
	GLint sampler_loc[8];
	/* uniform locations already looked up: the game asks for them by name on every
	 * palette swap, and vitaGL's glGetUniformLocation is a string search */
	struct { char *name; GLint loc; } ucache[24];
	int nucache;
	bool zero_at_alpha0;   /* output is (0,0,0,0) whenever the vertex alpha is 0 (see shader_zero_at_alpha0) */
	bool cacheable;        /* gfx_shader_set_cacheable: large sprites go through the palette cache */
	/* cacheable programs: the uniform values the game set, the cache key's input */
	struct { GLint loc; int n; float v[8]; } ushadow[24];
	int nushadow;
	/* shd_pal_swapper's uniforms (palswap_try) */
	bool palswap;
	GLint pal_uvs, pal_texel, pal_index, pal_pattern, pal_sampler;
} Prog;

#define MAX_PROG 64
static Prog progs[MAX_PROG];
static int nprogs;
static int cur_prog;

static GLuint white_tex;
static GLuint vbo;

#define MAX_VERTS 65536
/* deferred fills: see pend_apply */
typedef struct { bool on; float c[4]; int w, h; } PendFill;
static PendFill pend[MAX_TEX];
int g_no_pend;
static bool cmask_all = true;
static void clear_now(const float *c);
static void pend_apply(int t);
#define PX_EVERY 16
static unsigned px_frame;   /* frames done, for the sampled pixel estimate in gfx_flush */
static GfxVert verts[MAX_VERTS];
static int nverts;
static int batch_tex = -1, batch_prim = -1;

static float proj[16];
#ifdef PT_VITA
/* vitaGL's current colour table (textures.c); see gfx_tex_create_p8 */
extern void *color_table;
/* palettes of deleted P8 textures, freed once the GPU can no longer be reading them */
#define PAL_Q_MAX 8192
#define PAL_FREE_DELAY 4
static struct { void *p; unsigned frame; } pal_q[PAL_Q_MAX];
static int pal_q_head, pal_q_n;
static unsigned gfx_frame;

static void pal_defer_free(void *p)
{
	if (pal_q_n == PAL_Q_MAX) {   /* full: free the oldest early */
		vglFree(pal_q[pal_q_head].p);
		pal_q_head = (pal_q_head + 1) % PAL_Q_MAX;
		pal_q_n--;
	}
	int i = (pal_q_head + pal_q_n) % PAL_Q_MAX;
	pal_q[i].p = p;
	pal_q[i].frame = gfx_frame;
	pal_q_n++;
}
#endif
static int cur_target;
static int target_w, target_h;
static int unit_tex[8];   /* texture gfx_set_sampler bound to units 1..7 */
#ifdef PT_VITA
/* debug (ux0:data/PizzaTower/gpusync): while non-zero, every GPU operation is logged and
 * synced to the card, and each draw waits for the GPU, so after a GPU crash the last line
 * of log.txt names the operation that caused it. Counts down once per frame. */
int g_gpu_trace;
static void gpu_trace(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	fputs("[gpu] ", stderr);
	vfprintf(stderr, fmt, ap);
	fputc('\n', stderr);
	va_end(ap);
	fflush(stderr);
}
#define GT(...) do { if (g_gpu_trace) gpu_trace(__VA_ARGS__); } while (0)

/* debug (ux0:data/PizzaTower/gputime): wait for the GPU whenever drawing leaves a render
 * target (and after the swap, for the screen) and time the wait. The GPU then never runs
 * alongside the CPU, so the game slows down, but the waits give each target's GPU cost. */
int g_gpu_time;
uint64_t plat_time_us(void);
static uint64_t gtime_us[MAX_TEX], gtime_frame_us, gtime_max_us, gtime_total_us;
static int gtime_w[MAX_TEX], gtime_h[MAX_TEX], gtime_frames, gtime_max_frame;

void gfx_gpu_time_wait(int target)
{
	uint64_t t0 = plat_time_us();
	glFinish();
	uint64_t d = plat_time_us() - t0;
	int k = target > 0 && target < MAX_TEX ? target : 0;
	gtime_us[k] += d;
	gtime_frame_us += d;
	gtime_total_us += d;
	gtime_w[k] = target_w;
	gtime_h[k] = target_h;
}

void gfx_gpu_time_frame_end(int frame)
{
	if (gtime_frame_us > gtime_max_us)
		gtime_max_us = gtime_frame_us, gtime_max_frame = frame;
	gtime_frame_us = 0;
	gtime_frames++;
}

void gfx_gpu_time_report(void)
{
	if (!gtime_frames)
		return;
	double k = 1.0 / (1000.0 * gtime_frames);
	char buf[512];
	int n = 0;
	bool done[MAX_TEX] = { 0 };
	for (int r = 0; r < 6; r++) {   /* the six costliest targets */
		int best = -1;
		for (int i = 0; i < MAX_TEX; i++)
			if (gtime_us[i] && !done[i] && (best < 0 || gtime_us[i] > gtime_us[best]))
				best = i;
		if (best < 0)
			break;
		done[best] = true;
		n += snprintf(buf + n, sizeof buf - n, "%s%s %dx%d %.2f", r ? ", " : "", best == 0 ? "screen" : "surface",
		              gtime_w[best], gtime_h[best], gtime_us[best] * k);
		if (n >= (int)sizeof buf)
			break;
	}
	fprintf(stderr, "[gpu] per frame %.2f ms (slowest frame %d: %.2f ms): %s\n", gtime_total_us * k, gtime_max_frame,
	        gtime_max_us / 1000.0, buf);
	memset(gtime_us, 0, sizeof gtime_us);
	gtime_total_us = gtime_max_us = 0;
	gtime_frames = 0;
}
/* waiting on the GPU ends the GXM scene, so syncing every draw would give a render target
 * far more scenes per frame than it was created for (see vglSetupRenderTargetScenesNum in
 * main_vita.c); the trace only logs, and syncs once per frame at the swap */
#define GT_SYNC() ((void)0)
#define TEXW(id) ((id) > 0 && (id) < MAX_TEX && texs[id].used ? texs[id].w : -1)
#define TEXH(id) ((id) > 0 && (id) < MAX_TEX && texs[id].used ? texs[id].h : -1)
#else
#define GT(...) ((void)0)
#define GT_SYNC() ((void)0)
#endif
static int blend_state[5] = { -1, -1, -1, -1, -1 };
#ifdef PT_VITA
static GLuint clear_prog;
static GLint clear_col;
static const char *clear_vs =
	"attribute vec3 in_Position;\n"
	"attribute vec4 in_Colour;\n"
	"attribute vec2 in_TextureCoord;\n"
	"void main() { gl_Position = vec4(in_Position.xy, 0.0, 1.0); }\n";
static const char *clear_fs =
	"precision mediump float;\n"
	"uniform vec4 u_col;\n"
	"void main() { gl_FragColor = u_col; }\n";
#endif
static unsigned proj_stamp = 1;
static bool target_fbo;
static int filter_linear;
static bool atest_on;
static float atest_ref;

#ifdef PT_VITA
#define GLSL_VS_HEADER ""
#define GLSL_FS_HEADER "precision mediump float;\n"
#else
#define GLSL_VS_HEADER "#version 120\n"
#define GLSL_FS_HEADER "#version 120\n"
#endif

static const char *default_vs =
	GLSL_VS_HEADER
	"attribute vec3 in_Position;\n"
	"attribute vec4 in_Colour;\n"
	"attribute vec2 in_TextureCoord;\n"
	"uniform mat4 gm_Matrices[5];\n"
	"varying vec2 v_vTexcoord;\n"
	"varying vec4 v_vColour;\n"
	"void main() {\n"
	"  gl_Position = gm_Matrices[4] * vec4(in_Position, 1.0);\n"
	"  v_vColour = in_Colour;\n"
	"  v_vTexcoord = in_TextureCoord;\n"
	"}\n";

static const char *default_fs =
	GLSL_FS_HEADER
	"uniform sampler2D gm_BaseTexture;\n"
	"uniform bool gm_AlphaTestEnabled;\n"
	"uniform float gm_AlphaRefValue;\n"
	"varying vec2 v_vTexcoord;\n"
	"varying vec4 v_vColour;\n"
	"void main() {\n"
	"  vec4 c = v_vColour * texture2D(gm_BaseTexture, v_vTexcoord);\n"
	"  if (gm_AlphaTestEnabled && c.a <= gm_AlphaRefValue) discard;\n"
	"  gl_FragColor = c;\n"
	"}\n";

/* The default fragment shader without the alpha test, used whenever alpha test is off
 * (nearly always). On the Vita's PowerVR GPU a shader that can discard loses the fast
 * path even when it never does: in the console benchmark (2026-12-09) the rooms that ran
 * at 47-54 fps went to 60 with this, nothing else changed. */
static const char *default_fs_nodiscard =
	GLSL_FS_HEADER
	"uniform sampler2D gm_BaseTexture;\n"
	"varying vec2 v_vTexcoord;\n"
	"varying vec4 v_vColour;\n"
	"void main() {\n"
	"  gl_FragColor = v_vColour * texture2D(gm_BaseTexture, v_vTexcoord);\n"
	"}\n";
static int nd_prog;

/* the GL program bound, so switching between the two default shaders costs nothing when
 * it does not change */
static GLuint bound_prog;

static void use_prog(GLuint pr)
{
	if (pr != bound_prog) {
		pglUseProgram(pr);
		bound_prog = pr;
	}
}

/* ------------------------------------------------------------ helpers */

static GLuint compile(GLenum type, const char *src, char *log, int logsize)
{
	GLuint s = pglCreateShader(type);
	pglShaderSource(s, 1, &src, NULL);
	pglCompileShader(s);
	GLint ok = 0;
	pglGetShaderiv(s, GL_COMPILE_STATUS, &ok);
	if (!ok) {
		if (log && logsize > 0)
			pglGetShaderInfoLog(s, logsize, NULL, log);
		pglDeleteShader(s);
		return 0;
	}
	return s;
}

static void set_tex_filter(Tex *t, int linear)
{
	if (t->filter == linear)
		return;
	t->filter = linear;
	GLint f = linear ? GL_LINEAR : GL_NEAREST;
	pglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, f);
	pglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, f);
}

static void bind_tex(int tex)
{
	if (tex > 0 && tex < MAX_TEX && texs[tex].used) {
		pglBindTexture(GL_TEXTURE_2D, texs[tex].tex);
		set_tex_filter(&texs[tex], filter_linear);
	} else {
		pglBindTexture(GL_TEXTURE_2D, white_tex);
	}
}

static void upload_matrices(Prog *p)
{
	if (p->mat_stamp == proj_stamp || p->u_mat < 0)
		return;
	p->mat_stamp = proj_stamp;
	static const float ident[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
	float m[5][16];
	memcpy(m[0], ident, sizeof(ident));   /* view */
	memcpy(m[1], proj, sizeof(proj));     /* projection */
	memcpy(m[2], ident, sizeof(ident));   /* world */
	memcpy(m[3], ident, sizeof(ident));   /* world-view */
	memcpy(m[4], proj, sizeof(proj));     /* world-view-projection */
	pglUniformMatrix4fv(p->u_mat, 5, GL_FALSE, &m[0][0]);
}

/* ------------------------------------------------------------- public */

bool gfx_init(void)
{
	if (!load_gl())
		return false;
	unsigned char white[4] = { 255, 255, 255, 255 };
	pglGenTextures(1, &white_tex);
	pglBindTexture(GL_TEXTURE_2D, white_tex);
	pglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	pglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	pglTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, white);
	pglGenBuffers(1, &vbo);
	pglBindBuffer(GL_ARRAY_BUFFER, vbo);
	pglEnableVertexAttribArray(0);
	pglEnableVertexAttribArray(1);
	pglEnableVertexAttribArray(2);
	pglPixelStorei(GL_UNPACK_ALIGNMENT, 1);
	pglPixelStorei(GL_PACK_ALIGNMENT, 1);

	nprogs = 1;   /* slot 0 = default */
	char log[1024];
	int h = gfx_shader_create(default_vs, default_fs, log, sizeof(log));
	if (h <= 0) {
		fprintf(stderr, "[gfx] default shader failed: %s\n", log);
		return false;
	}
#ifdef PT_VITA
	{
		GLuint cv = compile(GL_VERTEX_SHADER, clear_vs, log, sizeof(log));
		GLuint cf = cv ? compile(GL_FRAGMENT_SHADER, clear_fs, log, sizeof(log)) : 0;
		if (!cf) {
			fprintf(stderr, "[gfx] clear shader failed: %s\n", log);
			return false;
		}
		clear_prog = pglCreateProgram();
		pglAttachShader(clear_prog, cv);
		pglAttachShader(clear_prog, cf);
		pglBindAttribLocation(clear_prog, 0, "in_Position");
		pglBindAttribLocation(clear_prog, 1, "in_Colour");
		pglBindAttribLocation(clear_prog, 2, "in_TextureCoord");
		pglLinkProgram(clear_prog);
		clear_col = pglGetUniformLocation(clear_prog, "u_col");
	}
#endif
	progs[0] = progs[h];
	nprogs = h;   /* reuse the slot */
	nd_prog = gfx_shader_create(default_vs, default_fs_nodiscard, log, sizeof(log));
	if (nd_prog <= 0)
		fprintf(stderr, "[gfx] no-discard shader failed: %s\n", log);
	cur_prog = -1;
	gfx_shader_use(0);
	gfx_set_blend(true, BF_SRC_ALPHA, BF_INV_SRC_ALPHA, BF_SRC_ALPHA, BF_INV_SRC_ALPHA);
	return true;
}

void gfx_shutdown(void) {}

/* diagnostics: textures / render targets created and freed so far, pixels uploaded */
unsigned g_gfx_tex_created, g_gfx_tex_freed, g_gfx_targets_created;
/* per-frame drawing counts for the [perf] log, and the bench mode (bench.txt on the Vita,
 * main_vita.c), to price what the GPU spends a frame on:
 *   1 = no clears, 2 = screen clear and Pre Draw's screen drawing skipped (draw.c; the
 *   application surface covers them), 3 = every draw samples the 1x1 white texture,
 *   4 = the base shader with the alpha-test discard always (as before 2026-12-09),
 *   5 = nothing drawn, 6 = only clears (and the render target passes they start) */
GfxStats g_gfx_stats;
int g_bench_mode;
bool g_gfx_drop_screen;   /* drop draws and clears aimed at the screen (bench mode 2) */
int g_draw_log;   /* debug: log this many draws (main_sdl.c PT_DRAW_LOG=<frame>) */
unsigned long long g_gfx_tex_pixels;

static int p8_expand(int w, int h, const void *palette, const uint8_t *indices);

int gfx_tex_create(int w, int h, const void *rgba)
{
	gfx_flush();
	for (int i = 1; i < MAX_TEX; i++) {
		if (texs[i].used)
			continue;
		Tex *t = &texs[i];
		memset(t, 0, sizeof(*t));
		t->used = true;
		g_gfx_tex_created++;
		g_gfx_tex_pixels += (unsigned long long)w * h;
		t->w = w;
		t->h = h;
		t->filter = -1;
		pglGenTextures(1, &t->tex);
		pglBindTexture(GL_TEXTURE_2D, t->tex);
		pglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
		pglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
		set_tex_filter(t, 0);
		GT("tex create %d: %dx%d rgba%s", i, w, h, rgba ? "" : " (empty)");
		pglTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
		if (rgba && (size_t)w * h <= 65536) {   /* palette strips: read by palswap_try */
			t->small_rgba = malloc((size_t)w * h * 4);
			if (t->small_rgba)
				memcpy(t->small_rgba, rgba, (size_t)w * h * 4);
		}
#ifdef PT_VITA
		t->gdata = rgba ? vglGetTexDataPointer(GL_TEXTURE_2D) : NULL;
#endif
		GT_SYNC();
		batch_tex = -1;
		return i;
	}
	return 0;
}

#ifdef PT_VITA
/* the GPU samples 8-bit paletted textures itself */
bool g_p8_expand;   /* debug: upload P8 atlases as RGBA8 instead (ux0:data/PizzaTower/p8expand) */

int gfx_tex_create_p8(int w, int h, const void *palette, const uint8_t *indices)
{
	/* tiny pages (the 2x1..4x4 palette strips entrance_1 brings in, sampled by the palette
	 * shader on a second texture unit) go up as RGBA: P8 textures that small crashed the
	 * GPU on the console, and RGBA costs nothing at that size */
	if (g_p8_expand || w < 8 || h < 8)
		return p8_expand(w, h, palette, indices);
	gfx_flush();
	for (int i = 1; i < MAX_TEX; i++) {
		if (texs[i].used)
			continue;
		Tex *t = &texs[i];
		memset(t, 0, sizeof(*t));
		t->used = true;
		t->w = w;
		t->h = h;
		t->filter = -1;
		glGenTextures(1, &t->tex);
		glBindTexture(GL_TEXTURE_2D, t->tex);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
		set_tex_filter(t, 0);
		/* vitaGL points the texture's GXM descriptor at its current colour table at upload
		 * time (then forgets it: palette_data is cleared, so glDeleteTextures never frees it)
		 * and frees that table on the next glColorTable call. Take ownership of it instead,
		 * so every P8 texture keeps its own palette (freed in gfx_tex_free, a few frames
		 * later). */
		g_diag_where = "gfx_tex_create_p8: glColorTable";
		glColorTable(GL_COLOR_TABLE, GL_RGBA, 256, GL_RGBA, GL_UNSIGNED_BYTE, palette);
		g_diag_where = "gfx_tex_create_p8: glTexImage2D";
		/* Given the indices, vitaGL copies them a pixel at a time through two function
		 * pointers (GL_RED -> P8 is not its fast path): ~70 ms per Mpx on the console, the
		 * whole of a page load's hitch. The texture is made empty instead and the rows copied
		 * into its memory (vitaGL's linear layout: rows padded to 8 bytes). */
		glTexImage2D(GL_TEXTURE_2D, 0, GL_COLOR_INDEX8_EXT, w, h, 0, GL_RED, GL_UNSIGNED_BYTE, NULL);
		t->pal = color_table;
		color_table = NULL;
		t->gdata = vglGetTexDataPointer(GL_TEXTURE_2D);
		if (t->gdata) {
			size_t stride = ((size_t)w + 7) & ~(size_t)7;
			uint8_t *dst = t->gdata;
			if (stride == (size_t)w)
				sceClibMemcpy(dst, indices, (size_t)w * h);
			else
				for (int y = 0; y < h; y++)
					sceClibMemcpy(dst + (size_t)y * stride, indices + (size_t)y * w, (size_t)w);
		}
		GT("tex create %d: %dx%d p8 (palette %p)", i, w, h, t->pal);
		GT_SYNC();
		batch_tex = -1;
		return i;
	}
	return 0;
}
#else
int gfx_tex_create_p8(int w, int h, const void *palette, const uint8_t *indices)
{
	int t = p8_expand(w, h, palette, indices);
	if (t > 0) {   /* kept for palswap_try, which makes swapped copies of the page */
		texs[t].pc_idx = malloc((size_t)w * h);
		texs[t].pc_pal = malloc(256 * 4);
		if (texs[t].pc_idx && texs[t].pc_pal) {
			memcpy(texs[t].pc_idx, indices, (size_t)w * h);
			memcpy(texs[t].pc_pal, palette, 256 * 4);
		} else {
			free(texs[t].pc_idx);
			free(texs[t].pc_pal);
			texs[t].pc_idx = NULL;
			texs[t].pc_pal = NULL;
		}
	}
	return t;
}
#endif

void gfx_tex_rows_p8(int tex, int y, int h, uint8_t *rows)
{
	Tex *t = tex > 0 && tex < MAX_TEX && texs[tex].used ? &texs[tex] : NULL;
	if (t && y >= 0 && h > 0 && y + h <= t->h) {
#ifdef PT_VITA
		if (t->gdata && t->pal) {
			size_t stride = ((size_t)t->w + 7) & ~(size_t)7;
			for (int j = 0; j < h; j++)
				sceClibMemcpy((uint8_t *)t->gdata + (size_t)(y + j) * stride, rows + (size_t)j * t->w, (size_t)t->w);
		}
#else
		uint32_t *px = t->pc_idx && t->pc_pal ? malloc((size_t)t->w * t->h * 4) : NULL;
		if (px) {
			memcpy(t->pc_idx + (size_t)y * t->w, rows, (size_t)h * t->w);
			const uint32_t *pal = (const uint32_t *)t->pc_pal;
			for (size_t i = 0, n = (size_t)t->w * t->h; i < n; i++)
				px[i] = pal[t->pc_idx[i]];
			gfx_flush();
			pglBindTexture(GL_TEXTURE_2D, t->tex);
			pglTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, t->w, t->h, 0, GL_RGBA, GL_UNSIGNED_BYTE, px);
			batch_tex = -1;
			free(px);
		}
#endif
	}
	free(rows);
}

/* P8 -> RGBA8 on the CPU (the PC path; on the Vita only with g_p8_expand) */
static int p8_expand(int w, int h, const void *palette, const uint8_t *indices)
{
	const uint32_t *pal = palette;
	uint32_t *px = malloc((size_t)w * h * 4);
	if (!px)
		return 0;
	for (size_t i = 0, n = (size_t)w * h; i < n; i++)
		px[i] = pal[indices[i]];
	int t = gfx_tex_create(w, h, px);
	free(px);
	return t;
}

static void pc_forget(int tex);
static void ps_forget(int tex);

/* Freed render targets are kept for the next surface of the same size: making one takes ~30 ms
 * on the console, and the game remakes some on every press (the hub computer's two 896x152 text
 * surfaces, a 60-70 ms hitch each time) or each time a boss door comes into view. The contents
 * are cleared on reuse, as for a new target. The oldest goes when there are too many. */
#define TPOOL_MAX 12
#define TPOOL_PIXELS (1u << 20)   /* 4 MB of RGBA */
typedef struct { GLuint tex, fbo; int w, h; } PoolTarget;
static PoolTarget tpool[TPOOL_MAX];
static int tpool_n;
static unsigned tpool_px;
unsigned g_gfx_targets_reused;

static void tpool_remove(int i)
{
	tpool_px -= (unsigned)tpool[i].w * (unsigned)tpool[i].h;
	tpool_n--;
	memmove(&tpool[i], &tpool[i + 1], sizeof tpool[0] * (size_t)(tpool_n - i));
}

/* Each target also holds 0.4-0.9 MB of system memory, outside vitaGL's pools (a GXM render
 * target for 8 scenes a frame). Pooled ones once used up the last of it, and the next target
 * could not be made: vitaGL then draws without a scene and writes through a null pointer
 * (crash on entering Don't Make a Sound). So nothing is pooled while that memory is short. */
static bool tpool_memory_low(void)
{
#ifdef PT_VITA
	SceKernelFreeMemorySizeInfo mi;
	mi.size = sizeof mi;
	if (sceKernelGetFreeMemorySize(&mi) < 0)
		return false;
	return mi.size_user < 10 * 1024 * 1024;
#else
	return false;
#endif
}

static void tpool_drop_oldest(void)
{
	pglDeleteFramebuffers(1, &tpool[0].fbo);
	pglDeleteTextures(1, &tpool[0].tex);
	tpool_remove(0);
}

/* 1 if the target went into the pool (its GL objects live on) */
static int tpool_put(const Tex *t)
{
	unsigned px = (unsigned)t->w * (unsigned)t->h;
	if (px > TPOOL_PIXELS / 2)
		return 0;
	if (tpool_memory_low()) {
		while (tpool_n)
			tpool_drop_oldest();
		return 0;
	}
	while (tpool_n && (tpool_n >= TPOOL_MAX || tpool_px + px > TPOOL_PIXELS))
		tpool_drop_oldest();
	tpool[tpool_n++] = (PoolTarget){ t->tex, t->fbo, t->w, t->h };
	tpool_px += px;
	return 1;
}

/* a texture slot holding a pooled target of this size, or 0 */
static int tpool_take(int w, int h)
{
	for (int k = tpool_n - 1; k >= 0; k--) {
		if (tpool[k].w != w || tpool[k].h != h)
			continue;
		for (int i = 1; i < MAX_TEX; i++) {
			if (texs[i].used)
				continue;
			Tex *t = &texs[i];
			memset(t, 0, sizeof(*t));
			t->used = true;
			t->w = w;
			t->h = h;
			t->tex = tpool[k].tex;
			t->fbo = tpool[k].fbo;
			t->filter = -1;
			tpool_remove(k);
			g_gfx_targets_reused++;
			batch_tex = -1;
			return i;
		}
		return 0;
	}
	return 0;
}

void gfx_tex_free(int tex)
{
	if (tex <= 0 || tex >= MAX_TEX || !texs[tex].used)
		return;
	gfx_flush();
	pend[tex].on = false;
	pc_forget(tex);
	ps_forget(tex);
	Tex *t = &texs[tex];
	free(t->small_rgba);
	free(t->pc_idx);
	free(t->pc_pal);
	t->small_rgba = NULL;
	t->pc_idx = NULL;
	t->pc_pal = NULL;
	t->gdata = NULL;
	GT("tex free %d: %dx%d%s%s", tex, t->w, t->h, t->fbo ? " target" : "",
	   tex == cur_target ? " (THE ACTIVE TARGET)" : "");
	if (!t->fbo || tex == cur_target || !tpool_put(t)) {
		if (t->fbo)
			pglDeleteFramebuffers(1, &t->fbo);
		pglDeleteTextures(1, &t->tex);
	}
	g_gfx_tex_freed++;
#ifdef PT_VITA
	if (t->pal)
		pal_defer_free(t->pal);
	t->pal = NULL;
#endif
	t->used = false;
	batch_tex = -1;
}

/* called once per presented frame */
void gfx_end_frame(void)
{
#ifdef PT_VITA
	if (g_gpu_trace > 0) {
		g_gpu_trace--;
		GT("---- frame end, VRAM free %u KB, RAM free %u KB", (unsigned)(vglMemFree(VGL_MEM_VRAM) / 1024),
		   (unsigned)(vglMemFree(VGL_MEM_RAM) / 1024));
	}
	gfx_frame++;
	while (pal_q_n > 0 && gfx_frame - pal_q[pal_q_head].frame >= PAL_FREE_DELAY) {
		vglFree(pal_q[pal_q_head].p);
		pal_q_head = (pal_q_head + 1) % PAL_Q_MAX;
		pal_q_n--;
	}
#endif
}

int gfx_target_create(int w, int h)
{
	gfx_flush();
	int id = tpool_take(w, h);
	Tex *t;
	if (id) {
		t = &texs[id];
		pglBindFramebuffer(GL_FRAMEBUFFER, t->fbo);
	} else {
		id = gfx_tex_create(w, h, NULL);
		if (!id)
			return 0;
		g_gfx_targets_created++;
		t = &texs[id];
		pglGenFramebuffers(1, &t->fbo);
		pglBindFramebuffer(GL_FRAMEBUFFER, t->fbo);
		pglFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t->tex, 0);
		if (pglCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
			fprintf(stderr, "[gfx] framebuffer %dx%d incomplete\n", w, h);
	}
	pglClearColor(0, 0, 0, 0);
	pglClear(GL_COLOR_BUFFER_BIT);
	GT_SYNC();
	GT("target %d ready (fbo %u)", id, t->fbo);
	/* back to whatever target was active (it used to always be the window, so a surface
	 * created while another one was the target lost the rest of that target's drawing) */
	if (cur_target > 0 && cur_target < MAX_TEX && texs[cur_target].used && texs[cur_target].fbo) {
		pglBindFramebuffer(GL_FRAMEBUFFER, texs[cur_target].fbo);
		target_fbo = true;
	} else {
		pglBindFramebuffer(GL_FRAMEBUFFER, 0);
		target_fbo = false;
	}
	return id;
}

static int vp[4];

void gfx_set_target(int tex, int w, int h)
{
	gfx_flush();
#ifdef PT_VITA
	if (g_gpu_time && tex != cur_target)
		gfx_gpu_time_wait(cur_target);
#endif
	if (tex != cur_target)
		g_gfx_stats.targets++;
	GT("set target %d (%dx%d)", tex, tex > 0 ? TEXW(tex) : w, tex > 0 ? TEXH(tex) : h);
	cur_target = tex;
	if (tex > 0 && tex < MAX_TEX && texs[tex].used && texs[tex].fbo) {
		pglBindFramebuffer(GL_FRAMEBUFFER, texs[tex].fbo);
		target_fbo = true;
		/* a surface may use only the top-left part of its texture (see surface_resize):
		 * draw into that part, which starts at texture row 0 */
		target_w = w > 0 && w < texs[tex].w ? w : texs[tex].w;
		target_h = h > 0 && h < texs[tex].h ? h : texs[tex].h;
	} else {
		pglBindFramebuffer(GL_FRAMEBUFFER, 0);
		target_fbo = false;
		target_w = w;
		target_h = h;
	}
	vp[0] = 0; vp[1] = 0; vp[2] = target_w; vp[3] = target_h;
	pglViewport(0, 0, target_w, target_h);
}

void gfx_tex_read(int tex, int x, int y, int w, int h, void *rgba)
{
	gfx_flush();
	if (tex > 0 && tex < MAX_TEX && pend[tex].on)
		pend_apply(tex);
	if (tex <= 0 || tex >= MAX_TEX || !texs[tex].fbo) {
		memset(rgba, 0, (size_t)w * h * 4);
		return;
	}
	pglBindFramebuffer(GL_FRAMEBUFFER, texs[tex].fbo);
	pglReadPixels(x, y, w, h, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
	gfx_set_target(cur_target, target_w, target_h);
}

void gfx_read_screen(int w, int h, void *rgba)
{
	gfx_flush();
	if (pend[0].on)
		pend_apply(0);
	pglBindFramebuffer(GL_FRAMEBUFFER, 0);
	uint8_t *tmp = malloc((size_t)w * h * 4);
	pglReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, tmp);
	for (int y = 0; y < h; y++)
		memcpy((uint8_t *)rgba + (size_t)y * w * 4, tmp + (size_t)(h - 1 - y) * w * 4, (size_t)w * 4);
	free(tmp);
	gfx_set_target(cur_target, target_w, target_h);
}

void gfx_set_viewport(int x, int y, int w, int h)
{
	gfx_flush();
	vp[0] = x; vp[1] = target_fbo ? y : target_h - y - h; vp[2] = w; vp[3] = h;
	pglViewport(vp[0], vp[1], vp[2], vp[3]);
}

void gfx_set_projection(float l, float t, float r, float b)
{
	gfx_flush();
	if (target_fbo) {   /* top of the picture goes to texture row 0 */
		float k = t; t = b; b = k;
	}
	memset(proj, 0, sizeof(proj));
	proj[0] = 2.0f / (r - l);
	proj[5] = 2.0f / (t - b);
	proj[10] = -1;
	proj[12] = -(r + l) / (r - l);
	proj[13] = -(t + b) / (t - b);
	proj[15] = 1;
	proj_stamp++;
}

/* Points the three attributes at n vertices. On the Vita they are drawn straight from
 * client memory: vitaGL copies them into its per-frame circular pool, which is reused,
 * whereas glBufferData on one VBO allocates new GPU memory for every batch (and Vita3K
 * kept a host copy of each, growing without bound). The PC re-fills one stream VBO. */
static void set_vertices(const GfxVert *v, int n)
{
#ifdef PT_VITA
	pglBindBuffer(GL_ARRAY_BUFFER, 0);
	const char *b = (const char *)v;
	(void)n;
#else
	pglBindBuffer(GL_ARRAY_BUFFER, vbo);
	pglBufferData(GL_ARRAY_BUFFER, n * sizeof(GfxVert), v, GL_STREAM_DRAW);
	const char *b = NULL;
#endif
	pglVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, sizeof(GfxVert), b + 0);
	pglVertexAttribPointer(1, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(GfxVert), b + 16);
	pglVertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE, sizeof(GfxVert), b + 8);
}

/* ---- deferred fills
 * A clear, or a solid full-target rectangle, is not drawn at once but kept as the target's
 * pending fill. It is dropped if an opaque draw then covers the whole target (Pizza Tower
 * clears the screen, fills it black, then copies the game picture over all of it with
 * blending off: two of the frame's ~10 screens of pixels, and the clear's own GPU scene,
 * for nothing), and drawn otherwise: before the next draw on that target, before the
 * target is sampled or read, and at the end of the frame for the window. */

static void restore_viewport(const int *v)
{
	memcpy(vp, v, sizeof vp);
	pglViewport(vp[0], vp[1], vp[2], vp[3]);
}

static void pend_apply(int t)
{
	if (t < 0 || t >= MAX_TEX || !pend[t].on)
		return;
	PendFill f = pend[t];
	pend[t].on = false;
	if (t == cur_target) {
		clear_now(f.c);
		return;
	}
	int ot = cur_target, ow = target_w, oh = target_h, ovp[4];
	memcpy(ovp, vp, sizeof ovp);
	gfx_set_target(t, f.w, f.h);
	clear_now(f.c);
	gfx_set_target(ot, ow, oh);
	restore_viewport(ovp);
}

/* the batch as one axis-aligned rectangle, in target pixels (GL orientation), drawn with the
 * whole target as the viewport and every colour channel written? */
static bool batch_rect(float r[4])
{
	if (batch_prim != GFX_TRIANGLES || nverts != 6 || !cmask_all || atest_on)
		return false;
	if (vp[0] != 0 || vp[1] != 0 || vp[2] != target_w || vp[3] != target_h)
		return false;
	float sx = proj[0] * target_w * 0.5f, ox = (proj[12] + 1) * target_w * 0.5f;
	float sy = proj[5] * target_h * 0.5f, oy = (proj[13] + 1) * target_h * 0.5f;
	if (proj[1] != 0 || proj[4] != 0)
		return false;
	float xa = verts[0].x * sx + ox, ya = verts[0].y * sy + oy, xb = xa, yb = ya;
	for (int i = 1; i < 6; i++) {
		float x = verts[i].x * sx + ox, y = verts[i].y * sy + oy;
		if (x != xa && x != xb) {
			if (xb != xa)
				return false;
			xb = x;
		}
		if (y != ya && y != yb) {
			if (yb != ya)
				return false;
			yb = y;
		}
	}
	float x0 = fminf(xa, xb), x1 = fmaxf(xa, xb), y0 = fminf(ya, yb), y1 = fmaxf(ya, yb);
	r[0] = x0, r[1] = y0, r[2] = x1, r[3] = y1;
	/* two triangles that tile the rectangle: their areas add up to it */
	double area = 0;
	for (int i = 0; i < 6; i += 3) {
		float ax = verts[i].x * sx + ox, ay = verts[i].y * sy + oy;
		float bx = verts[i + 1].x * sx + ox, by = verts[i + 1].y * sy + oy;
		float cx = verts[i + 2].x * sx + ox, cy = verts[i + 2].y * sy + oy;
		area += fabs((double)(bx - ax) * (cy - ay) - (double)(cx - ax) * (by - ay)) * 0.5;
	}
	return x1 > x0 && y1 > y0 && fabs(area - (double)(x1 - x0) * (y1 - y0)) < 1;
}

static bool rect_covers_target(const float r[4])
{
	return r[0] <= 0 && r[1] <= 0 && r[2] >= target_w && r[3] >= target_h;
}

static void clear_area(const float *c, int x0, int y0, int x1, int y1);

static bool prog_is_default(void) { return cur_prog == 0; }

/* draw-time handling of pending fills; true if the batch needs no drawing */
static bool pend_before_draw(void)
{
	if (g_no_pend)
		return false;
	float r[4];
	bool rect = batch_rect(r);
	bool cover = rect && rect_covers_target(r);
	/* a solid, opaque, untextured rectangle over the whole target is itself a fill */
	if (cover && batch_tex <= 0 && prog_is_default()) {
		uint32_t c = verts[0].col;
		bool same = true;
		for (int i = 1; i < 6; i++)
			same &= verts[i].col == c;
		bool opaque_blend = !blend_state[0] ||
			((c >> 24) == 255 && blend_state[1] == BF_SRC_ALPHA && blend_state[2] == BF_INV_SRC_ALPHA &&
			 (blend_state[3] == BF_SRC_ALPHA || blend_state[3] == BF_ONE) &&
			 (blend_state[4] == BF_INV_SRC_ALPHA || blend_state[4] == BF_ZERO));
		if (same && opaque_blend && cur_target >= 0 && cur_target < MAX_TEX) {
			PendFill *f = &pend[cur_target];
			f->on = true;
			f->c[0] = (c & 0xff) / 255.0f;
			f->c[1] = ((c >> 8) & 0xff) / 255.0f;
			f->c[2] = ((c >> 16) & 0xff) / 255.0f;
			f->c[3] = blend_state[0] ? 1.0f : (c >> 24) / 255.0f;
			f->w = target_w;
			f->h = target_h;
			g_gfx_stats.fills_deferred++;
			return true;
		}
	}
	if (cur_target >= 0 && cur_target < MAX_TEX && pend[cur_target].on) {
		/* an opaque copy over everything (blending off, the default shader) hides the fill */
		if (cover && !blend_state[0] && prog_is_default()) {
			pend[cur_target].on = false;
			g_gfx_stats.fills_dropped++;
		} else if (rect && !blend_state[0] && prog_is_default()) {
			/* an opaque copy over part of it (the Vita's 960x540 game picture on its 960x544
			 * screen): the fill is only needed around it. The strips reach a pixel into it, so no
			 * rounding at its edges can leave a gap; it is drawn over them. */
			const float *c = pend[cur_target].c;
			int W = target_w, H = target_h;
			int x0 = (int)fmaxf(0, fminf(W, ceilf(r[0] + 0.5f))), x1 = (int)fmaxf(0, fminf(W, floorf(r[2] - 0.5f)));
			int y0 = (int)fmaxf(0, fminf(H, ceilf(r[1] + 0.5f))), y1 = (int)fmaxf(0, fminf(H, floorf(r[3] - 0.5f)));
			pend[cur_target].on = false;
			if (x1 <= x0 || y1 <= y0) {
				clear_area(c, 0, 0, W, H);
			} else {
				if (y0 > 0) clear_area(c, 0, 0, W, y0);
				if (y1 < H) clear_area(c, 0, y1, W, H);
				if (x0 > 0) clear_area(c, 0, y0, x0, y1);
				if (x1 < W) clear_area(c, x1, y0, W, y1);
				g_gfx_stats.fills_dropped++;
			}
		} else {
			pend_apply(cur_target);
		}
	}
	return false;
}

/* a batch that leaves the target as it is: every vertex alpha 0, a shader whose output
 * alpha is then 0 (and colour too, unless the colour factor ignores it), and blend factors
 * that keep the destination */
static bool batch_is_noop(void)
{
	if (g_no_pend || !blend_state[0] || nverts == 0 || atest_on)
		return false;
	for (int i = 0; i < nverts; i++)
		if (verts[i].col >> 24)
			return false;
	bool zero_rgb = progs[cur_prog].zero_at_alpha0;   /* (0,0,0,0) out */
	if (!zero_rgb && !prog_is_default())
		return false;   /* unknown shader: anything */
	int sf = blend_state[1], df = blend_state[2], saf = blend_state[3], daf = blend_state[4];
	bool src_ok = zero_rgb ? true : (sf == BF_ZERO || sf == BF_SRC_ALPHA || sf == BF_SRC_ALPHA_SAT);
	bool srca_ok = zero_rgb ? true : (saf == BF_ZERO || saf == BF_SRC_ALPHA || saf == BF_ONE || saf == BF_SRC_ALPHA_SAT);
	bool dst_ok = (df == BF_ONE || df == BF_INV_SRC_ALPHA) && (daf == BF_ONE || daf == BF_INV_SRC_ALPHA);
	return src_ok && srca_ok && dst_ok;
}

static void clear_now(const float *c) { clear_area(c, 0, 0, target_w, target_h); }

/* fills target pixels [x0,x1) x [y0,y1), GL orientation, ignoring blending */
static void clear_area(const float *c, int x0, int y0, int x1, int y1)
{
	if (x1 <= x0 || y1 <= y0)
		return;
	bool whole = x0 <= 0 && y0 <= 0 && x1 >= target_w && y1 >= target_h;
#ifdef PT_VITA
	/* vitaGL's colour glClear shows nothing under Vita3K, so clear with a quad
	 * (vitaGL clears with a quad internally too; colour mask and scissor apply the same way) */
	float l = -1 + 2.0f * x0 / target_w, r = -1 + 2.0f * x1 / target_w;
	float b = -1 + 2.0f * y0 / target_h, t = -1 + 2.0f * y1 / target_h;
	if (whole)
		l = b = -1, r = t = 1;
	const GfxVert full[6] = {
		{ l, b, 0, 0, 0 }, { r, b, 0, 0, 0 }, { r, t, 0, 0, 0 },
		{ l, b, 0, 0, 0 }, { r, t, 0, 0, 0 }, { l, t, 0, 0, 0 },
	};
	use_prog(clear_prog);
	pglUniform4fv(clear_col, 1, c);
	if (blend_state[0] > 0)
		pglDisable(GL_BLEND);
	pglViewport(0, 0, target_w, target_h);
	GT("clear target %d (%dx%d)", cur_target, target_w, target_h);
	set_vertices(full, 6);
	pglDrawArrays(GL_TRIANGLES, 0, 6);
	GT_SYNC();
	pglViewport(vp[0], vp[1], vp[2], vp[3]);
	if (blend_state[0] > 0)
		pglEnable(GL_BLEND);
	use_prog(progs[cur_prog].prog);
#else
	pglClearColor(c[0], c[1], c[2], c[3]);
	if (!whole) {
		pglEnable(GL_SCISSOR_TEST);   /* the game never scissors, so off is the state to restore */
		pglScissor(x0, y0, x1 - x0, y1 - y0);
	}
	pglClear(GL_COLOR_BUFFER_BIT);
	if (!whole)
		pglDisable(GL_SCISSOR_TEST);
#endif
	g_gfx_stats.pixels += (double)(x1 - x0) * (y1 - y0);
}

/* end of the frame: the window's pending fill must be on screen */
static void pc_age(void);

void gfx_frame_done(void)
{
	gfx_flush();
	if (pend[0].on)
		pend_apply(0);
	px_frame++;
	pc_age();
}

void gfx_clear(uint32_t rgb, float alpha)
{
	gfx_flush();
	g_gfx_stats.clears++;
	if (g_draw_log)
		fprintf(stderr, "[draw] target %d (%dx%d) clear %.0f px alpha %.2f\n", cur_target, target_w, target_h,
		        (double)target_w * target_h, alpha);
	if (g_bench_mode == 1 || g_bench_mode == 5 || (g_gfx_drop_screen && !target_fbo))
		return;
	float c[4] = { (rgb & 0xff) / 255.0f, ((rgb >> 8) & 0xff) / 255.0f, ((rgb >> 16) & 0xff) / 255.0f, alpha };
	if (cur_target >= 0 && cur_target < MAX_TEX) {
		if (cmask_all && !g_no_pend) {   /* kept as the target's pending fill (above) */
			PendFill *f = &pend[cur_target];
			f->on = true;
			memcpy(f->c, c, sizeof f->c);
			f->w = target_w;
			f->h = target_h;
			g_gfx_stats.fills_deferred++;
			return;
		}
		pend_apply(cur_target);   /* a masked clear goes over the earlier fill */
	}
	clear_now(c);
}

static GLenum bf(int f)
{
	switch (f) {
	case BF_ZERO: return GL_ZERO;
	case BF_ONE: return GL_ONE;
	case BF_SRC_COLOR: return GL_SRC_COLOR;
	case BF_INV_SRC_COLOR: return GL_ONE_MINUS_SRC_COLOR;
	case BF_SRC_ALPHA: return GL_SRC_ALPHA;
	case BF_INV_SRC_ALPHA: return GL_ONE_MINUS_SRC_ALPHA;
	case BF_DEST_ALPHA: return GL_DST_ALPHA;
	case BF_INV_DEST_ALPHA: return GL_ONE_MINUS_DST_ALPHA;
	case BF_DEST_COLOR: return GL_DST_COLOR;
	case BF_INV_DEST_COLOR: return GL_ONE_MINUS_DST_COLOR;
	case BF_SRC_ALPHA_SAT: return GL_SRC_ALPHA_SATURATE;
	default: return GL_ONE;
	}
}

void gfx_set_blend(bool enable, int src, int dst, int src_a, int dst_a)
{
	int s[5] = { enable, src, dst, src_a, dst_a };
	if (memcmp(s, blend_state, sizeof(s)) == 0)
		return;
	gfx_flush();
	memcpy(blend_state, s, sizeof(s));
	PROF_SZONE_BEGIN(PZ_GLSTATE);
	if (enable) {
		pglEnable(GL_BLEND);
		pglBlendFuncSeparate(bf(src), bf(dst), bf(src_a), bf(dst_a));
	} else {
		pglDisable(GL_BLEND);
	}
	PROF_SZONE_END(PZ_GLSTATE);
}

void gfx_set_filter(bool linear)
{
	if (filter_linear == (int)linear)
		return;
	gfx_flush();
	filter_linear = linear;
}

void gfx_set_colormask(bool r, bool g, bool b, bool a)
{
	gfx_flush();
	pglColorMask(r, g, b, a);
	cmask_all = r && g && b && a;
}

void gfx_set_alphatest(bool enable, float ref)
{
	if (atest_on == enable && atest_ref == ref)
		return;
	gfx_flush();
	atest_on = enable;
	atest_ref = ref;
}

/* A quad that samples a target holding nothing but its pending fill is a rectangle of one
 * colour: drawn as that, the target's fill is never needed. Tower floor 5 is darkened this
 * way all the time: a screen-sized surface filled black, copied to a second one, and that
 * one drawn over the room at half strength. Only with the shaders known to multiply the
 * vertex colour by the texture, and only when the product of the two 8-bit colours is
 * exact. False: draw it the ordinary way. */
static bool solid_verts(int tex, const GfxVert *v, int n, GfxVert out[6])
{
	if (g_no_pend || n != 6 || !(cur_prog == 0 || progs[cur_prog].zero_at_alpha0) || tex == cur_target)
		return false;
	for (int i = 0; i < n; i++) {
		uint32_t c = 0;
		for (int k = 0; k < 4; k++) {
			float f = pend[tex].c[k];
			unsigned a = (v[i].col >> (8 * k)) & 255, b = (unsigned)(f * 255 + 0.5f);
			if (f != 0 && f != 1 && a != 0 && a != 255)
				return false;
			c |= (a == 255 ? b : b == 255 ? a : 0) << (8 * k);
		}
		out[i] = v[i];
		out[i].col = c;
	}
	return true;
}

void gfx_draw(int tex, int prim, const GfxVert *v, int n)
{
	if (n <= 0)
		return;
	GfxVert sv[6];
	if (tex > 0 && tex < MAX_TEX && pend[tex].on) {   /* sampling a target: its fill first */
		if (solid_verts(tex, v, n, sv)) {
			v = sv;
			tex = 0;
		} else {
			gfx_flush();
			pend_apply(tex);
		}
	}
	if (tex != batch_tex || prim != batch_prim || nverts + n > MAX_VERTS) {
		gfx_flush();
		batch_tex = tex;
		batch_prim = prim;
	}
	if (n > MAX_VERTS)
		n = MAX_VERTS;
	memcpy(verts + nverts, v, n * sizeof(GfxVert));
	nverts += n;
}

static bool pc_try(void);
static bool palswap_try(void);

static void gfx_flush_inner(void);

void gfx_flush(void)
{
	if (nverts == 0)
		return;
	PROF_SZONE_BEGIN(PZ_FLUSH);
	gfx_flush_inner();
	PROF_SZONE_END(PZ_FLUSH);
}

static void gfx_flush_inner(void)
{
	if (batch_is_noop()) {
		g_gfx_stats.noops_skipped++;
		nverts = 0;
		return;
	}
	if (palswap_try())
		return;
	if (pc_try())
		return;
	PROF_SZONE_BEGIN(PZ_FL_PEND);
	bool pend_done = pend_before_draw();
	PROF_SZONE_END(PZ_FL_PEND);
	if (pend_done) {
		nverts = 0;
		return;
	}
	g_gfx_stats.draws++;
	g_gfx_stats.verts += nverts;
	double drawn_px = 0;
	/* The pixel estimate is a per-triangle loop (~1600 triangles a frame): on the Vita that
	 * cost landed on whatever draw call flushed the batch. Only every PX_EVERY-th frame
	 * counts, scaled up; the stats are 5-second averages. */
	bool px_frame_on = (px_frame % PX_EVERY) == 0;
	if (batch_prim != GFX_LINES && (px_frame_on || g_draw_log)) {
		/* pixels covered on the target: each triangle's area in pixels, scaled by how much
		 * of its bounding box is on the target (an estimate, exact for axis-aligned quads) */
		float sx = proj[0] * target_w * 0.5f, ox = (proj[12] + 1) * target_w * 0.5f;
		float sy = proj[5] * target_h * 0.5f, oy = (proj[13] + 1) * target_h * 0.5f;
		for (int i = 0; i + 2 < nverts; i += 3) {
			float x[3], y[3];
			for (int k = 0; k < 3; k++) {
				x[k] = verts[i + k].x * sx + ox;
				y[k] = verts[i + k].y * sy + oy;
			}
			float c = (x[1] - x[0]) * (y[2] - y[0]) - (x[2] - x[0]) * (y[1] - y[0]);
			float area = (c < 0 ? -c : c) * 0.5f;
			float x0 = fminf(x[0], fminf(x[1], x[2])), x1 = fmaxf(x[0], fmaxf(x[1], x[2]));
			float y0 = fminf(y[0], fminf(y[1], y[2])), y1 = fmaxf(y[0], fmaxf(y[1], y[2]));
			float bw = x1 - x0, bh = y1 - y0;
			if (bw <= 0 || bh <= 0)
				continue;
			float cw = fminf(x1, (float)target_w) - fmaxf(x0, 0), ch = fminf(y1, (float)target_h) - fmaxf(y0, 0);
			if (cw > 0 && ch > 0)
				drawn_px += area * (cw * ch) / (bw * bh);
		}
		if (px_frame_on)
			g_gfx_stats.pixels += drawn_px * PX_EVERY;
	}
	if (g_draw_log) {
		g_draw_log--;
		unsigned amin = 255, amax = 0;
		for (int i = 0; i < nverts; i++) {
			unsigned a = (unsigned)(verts[i].col >> 24);
			amin = a < amin ? a : amin;
			amax = a > amax ? a : amax;
		}
		float bx0 = 1e9f, by0 = 1e9f, bx1 = -1e9f, by1 = -1e9f;
		for (int i = 0; i < nverts; i++) {
			bx0 = fminf(bx0, verts[i].x), bx1 = fmaxf(bx1, verts[i].x);
			by0 = fminf(by0, verts[i].y), by1 = fmaxf(by1, verts[i].y);
		}
		fprintf(stderr, "[draw] target %d (%dx%d) shader %d tex %d (%dx%d) %d verts %.0f px alpha %u-%u blend %d %d %d"
		        " box %.0f,%.0f-%.0f,%.0f proj %.4g %.4g %.4g %.4g %.4g %.4g\n",
		        cur_target, target_w, target_h, cur_prog, batch_tex,
		        batch_tex > 0 && batch_tex < MAX_TEX ? texs[batch_tex].w : 0,
		        batch_tex > 0 && batch_tex < MAX_TEX ? texs[batch_tex].h : 0, nverts, drawn_px, amin, amax,
		        blend_state[0], blend_state[1], blend_state[2], bx0, by0, bx1, by1, proj[0], proj[1], proj[4],
		        proj[5], proj[12], proj[13]);
	}
	if (g_bench_mode == 5 || g_bench_mode == 6 || (g_gfx_drop_screen && !target_fbo)) {
		nverts = 0;
		return;
	}
	Prog *p = &progs[cur_prog];
	if (cur_prog == 0 && !atest_on && nd_prog > 0 && g_bench_mode != 4)
		p = &progs[nd_prog];
	/* bench 7: the screen passes without the game's shader (shd_aa); bench 8: no game
	 * shaders anywhere (palette swaps and the rest drawn plain) */
	if ((g_bench_mode == 7 && !target_fbo && cur_prog != 0) || (g_bench_mode == 8 && cur_prog != 0))
		p = &progs[nd_prog > 0 && !atest_on ? nd_prog : 0];
	PROF_SZONE_BEGIN(PZ_FL_SETUP);
	use_prog(p->prog);
	upload_matrices(p);
	if (p->u_atest >= 0)
		pglUniform1i(p->u_atest, atest_on);
	if (p->u_aref >= 0)
		pglUniform1f(p->u_aref, atest_ref);
	pglActiveTexture(GL_TEXTURE0);
	bind_tex(g_bench_mode == 3 ? 0 : batch_tex);
	PROF_SZONE_END(PZ_FL_SETUP);
	const char *prev_where = g_diag_where;
	g_diag_where = "gfx_flush: glDrawArrays";
	GT("draw shader %d tex %d (%dx%d) target %d, %d verts", cur_prog, batch_tex, TEXW(batch_tex),
	   TEXH(batch_tex), cur_target, nverts);
	if (g_prof_on && !g_gfx_rt)
		prof_gfx_begin();
	set_vertices(verts, nverts);
	pglDrawArrays(batch_prim == GFX_LINES ? GL_LINES : GL_TRIANGLES, 0, nverts);
	GT_SYNC();
	if (g_prof_on && !g_gfx_rt)
		prof_gfx_end(nverts);
	g_diag_where = prev_where;
	nverts = 0;
}

/* Recognises the one fragment shape known to output (0,0,0,0) when the vertex alpha is 0:
 * colour = vertex colour * texture, written premultiplied (rgb * a, a). Pizza Tower's
 * shd_alphafix is that; its GUI flash rectangle is drawn every frame at alpha 0. */
static bool shader_zero_at_alpha0(const char *fs)
{
	const char *m = fs ? strstr(fs, "void main") : NULL;
	if (!m)
		return false;
	char buf[512];
	int n = 0;
	for (const char *q = m; *q && n < (int)sizeof buf - 1; q++)
		if (*q != ' ' && *q != '\t' && *q != '\r' && *q != '\n')
			buf[n++] = *q;
	buf[n] = 0;
	return strcmp(buf, "voidmain(){vec4col=v_vColour*texture2D(gm_BaseTexture,v_vTexcoord);"
	                   "gl_FragColor=vec4(col.rgb*col.a,col.a);}") == 0;
}

#ifdef PT_VITA
#include <psp2/io/stat.h>
/* Compiled shaders are kept on the card: vitaGL's runtime compiler takes 330-680 ms a shader
 * on the console (console_prof16.log), a hitch the first time each one is drawn. The file
 * name is a hash of both sources; the file is a header (magic, version, payload length,
 * payload hash) and glGetProgramBinary's data, which glProgramBinary takes back. A file that
 * does not check out is ignored and written again. Delete the folder to start over. */
#define SC_DIR "ux0:data/PizzaTower/shadercache"
#define SC_MAGIC 0x43535450u   /* "PTSC" */
#define SC_VERSION 1u          /* bump when vitaGL or the shader translation changes */
unsigned g_shader_cache_hits, g_shader_cache_stores;

static uint64_t sc_fnv(uint64_t h, const void *p, size_t n)
{
	const uint8_t *b = p;
	while (n--) {
		h ^= *b++;
		h *= 0x100000001b3ull;
	}
	return h;
}

static void sc_name(const char *vs, const char *fs, char *out, size_t n)
{
	uint32_t v = SC_VERSION;
	uint64_t h = sc_fnv(0xcbf29ce484222325ull, &v, sizeof v);
	h = sc_fnv(h, vs, strlen(vs) + 1);
	h = sc_fnv(h, fs, strlen(fs) + 1);
	snprintf(out, n, SC_DIR "/%016llx.bin", (unsigned long long)h);
}

static GLuint sc_load(const char *path)
{
	FILE *f = fopen(path, "rb");
	if (!f)
		return 0;
	fseek(f, 0, SEEK_END);
	long len = ftell(f);
	fseek(f, 0, SEEK_SET);
	uint8_t *buf = len > 16 && len < (4 << 20) ? malloc(len) : NULL;
	bool ok = buf && fread(buf, 1, len, f) == (size_t)len;
	fclose(f);
	uint32_t hdr[4];
	if (ok)
		memcpy(hdr, buf, sizeof hdr);
	ok = ok && hdr[0] == SC_MAGIC && hdr[1] == SC_VERSION && hdr[2] == (uint32_t)(len - 16) &&
	     hdr[3] == (uint32_t)sc_fnv(0xcbf29ce484222325ull, buf + 16, len - 16);
	GLuint pr = 0;
	if (ok) {
		pr = pglCreateProgram();
		glProgramBinary(pr, 0, buf + 16, (GLsizei)(len - 16));
		GLint linked = 0;
		pglGetProgramiv(pr, GL_LINK_STATUS, &linked);
		if (!linked) {
			glDeleteProgram(pr);
			pr = 0;
		}
	}
	if (!pr)
		fprintf(stderr, "[shader] cached %s not usable, compiling\n", path);
	free(buf);
	return pr;
}

static void sc_store(const char *path, GLuint pr)
{
	GLint len = 0;
	pglGetProgramiv(pr, GL_PROGRAM_BINARY_LENGTH, &len);
	if (len <= 0 || len > (4 << 20))
		return;
	const GLsizei room = len + 4096;   /* glGetProgramBinary does not check the size */
	uint8_t *buf = malloc(16 + room);
	if (!buf)
		return;
	GLsizei got = 0;
	GLenum fmt = 0;
	glGetProgramBinary(pr, room, &got, &fmt, buf + 16);
	if (got > 0 && got <= room) {
		uint32_t hdr[4] = { SC_MAGIC, SC_VERSION, (uint32_t)got,
		                    (uint32_t)sc_fnv(0xcbf29ce484222325ull, buf + 16, got) };
		memcpy(buf, hdr, sizeof hdr);
		sceIoMkdir(SC_DIR, 0777);
		char tmp[300];
		snprintf(tmp, sizeof tmp, "%s.tmp", path);
		FILE *f = fopen(tmp, "wb");
		bool ok = f && fwrite(buf, 1, 16 + got, f) == (size_t)(16 + got);
		if (f && fclose(f) != 0)
			ok = false;
		if (ok && rename(tmp, path) == 0)
			g_shader_cache_stores++;
		else
			remove(tmp);
	}
	free(buf);
}
#endif

int gfx_shader_create(const char *vs, const char *fs, char *log, int logsize)
{
	if (log && logsize > 0)
		log[0] = 0;
	if (nprogs >= MAX_PROG)
		return 0;
	GLuint pr = 0;
#ifdef PT_VITA
	char scpath[128];
	sc_name(vs, fs, scpath, sizeof scpath);
	pr = sc_load(scpath);
	if (pr)
		g_shader_cache_hits++;
#endif
	if (!pr) {
		GLuint v = compile(GL_VERTEX_SHADER, vs, log, logsize);
		if (!v)
			return 0;
		GLuint f = compile(GL_FRAGMENT_SHADER, fs, log, logsize);
		if (!f) {
			pglDeleteShader(v);
			return 0;
		}
		pr = pglCreateProgram();
		pglAttachShader(pr, v);
		pglAttachShader(pr, f);
		pglBindAttribLocation(pr, 0, "in_Position");
		pglBindAttribLocation(pr, 1, "in_Colour");
		pglBindAttribLocation(pr, 2, "in_TextureCoord");
		pglLinkProgram(pr);
		pglDeleteShader(v);
		pglDeleteShader(f);
		GLint ok = 0;
		pglGetProgramiv(pr, GL_LINK_STATUS, &ok);
		if (!ok) {
			if (log && logsize > 0)
				pglGetProgramInfoLog(pr, logsize, NULL, log);
			return 0;
		}
#ifdef PT_VITA
		sc_store(scpath, pr);
#endif
	}
	Prog *p = &progs[nprogs];
	memset(p, 0, sizeof(*p));
	p->prog = pr;
	p->zero_at_alpha0 = shader_zero_at_alpha0(fs);
	p->u_mat = pglGetUniformLocation(pr, "gm_Matrices");
	p->u_tex = pglGetUniformLocation(pr, "gm_BaseTexture");
	p->u_atest = pglGetUniformLocation(pr, "gm_AlphaTestEnabled");
	p->u_aref = pglGetUniformLocation(pr, "gm_AlphaRefValue");
	for (int i = 0; i < 8; i++)
		p->sampler_loc[i] = -1;
	use_prog(pr);
	if (p->u_tex >= 0)
		pglUniform1i(p->u_tex, 0);
	if (cur_prog >= 0 && cur_prog < nprogs)
		use_prog(progs[cur_prog].prog);
	return nprogs++;
}

void gfx_shader_use(int sh)
{
	if (sh < 0 || sh >= nprogs || !progs[sh].prog)
		sh = 0;
	if (sh)
		g_gfx_stats.shader_sets++;
	if (sh == cur_prog)
		return;
	gfx_flush();
	GT("use shader %d", sh);
	cur_prog = sh;
	/* bound now so the game's uniform calls reach it; for the default shader gfx_flush
	 * picks the variant */
	use_prog(progs[sh].prog);
}

int gfx_shader_uniform(int sh, const char *name)
{
	if (sh <= 0 || sh >= nprogs)
		return -1;
	Prog *p = &progs[sh];
	for (int i = 0; i < p->nucache; i++)
		if (strcmp(p->ucache[i].name, name) == 0)
			return p->ucache[i].loc;
	GLint loc = pglGetUniformLocation(p->prog, name);
	if (p->nucache < (int)(sizeof(p->ucache) / sizeof(p->ucache[0]))) {
		p->ucache[p->nucache].name = strdup(name);
		p->ucache[p->nucache].loc = loc;
		p->nucache++;
	}
	return loc;
}

/* records a uniform value of a cacheable program (part of the palette cache's key) */
static void ushadow_set(GLint loc, int n, const float *v)
{
	Prog *p = &progs[cur_prog];
	if (!p->cacheable)
		return;
	int i = 0;
	while (i < p->nushadow && p->ushadow[i].loc != loc)
		i++;
	if (i == p->nushadow) {
		if (i >= (int)(sizeof p->ushadow / sizeof p->ushadow[0])) {
			p->cacheable = false;   /* more uniforms than the key holds: never cache it */
			return;
		}
		p->nushadow++;
		p->ushadow[i].loc = loc;
	}
	if (n > 8) {
		p->cacheable = false;
		return;
	}
	p->ushadow[i].n = n;
	memset(p->ushadow[i].v, 0, sizeof p->ushadow[i].v);
	memcpy(p->ushadow[i].v, v, (size_t)n * sizeof(float));
}

void gfx_shader_set_cacheable(int sh)
{
	if (sh > 0 && sh < nprogs) {
		Prog *p = &progs[sh];
		p->cacheable = true;
		p->pal_uvs = pglGetUniformLocation(p->prog, "palette_UVs");
		p->pal_texel = pglGetUniformLocation(p->prog, "texel_size");
		p->pal_index = pglGetUniformLocation(p->prog, "palette_index");
		p->pal_pattern = pglGetUniformLocation(p->prog, "pattern_enabled");
		p->pal_sampler = pglGetUniformLocation(p->prog, "palette_texture");
		p->palswap = p->pal_uvs >= 0 && p->pal_texel >= 0 && p->pal_index >= 0 && p->pal_sampler >= 0;
	}
}

void gfx_uniform_f(int loc, int n, const float *v)
{
	if (loc < 0)
		return;
	gfx_flush();
	use_prog(progs[cur_prog].prog);
	GT("shader %d uniform %d = %g %g %g %g", cur_prog, loc, v[0], n > 1 ? v[1] : 0.0, n > 2 ? v[2] : 0.0,
	   n > 3 ? v[3] : 0.0);
	ushadow_set(loc, n, v);
	switch (n) {
	case 1: pglUniform1fv(loc, 1, v); break;
	case 2: pglUniform2fv(loc, 1, v); break;
	case 3: pglUniform3fv(loc, 1, v); break;
	default: pglUniform4fv(loc, 1, v); break;
	}
}

void gfx_uniform_farray(int loc, int count, const float *v)
{
	if (loc < 0)
		return;
	gfx_flush();
	use_prog(progs[cur_prog].prog);
	ushadow_set(loc, count, v);
	pglUniform1fv(loc, count, v);
}

void gfx_uniform_i(int loc, int n, const int *v)
{
	if (loc < 0)
		return;
	gfx_flush();
	use_prog(progs[cur_prog].prog);
	{
		float fv[4];
		for (int i = 0; i < n && i < 4; i++)
			fv[i] = (float)v[i];
		ushadow_set(loc, n < 4 ? n : 4, fv);
	}
	switch (n) {
	case 1: pglUniform1iv(loc, 1, v); break;
	case 2: pglUniform2iv(loc, 1, v); break;
	case 3: pglUniform3iv(loc, 1, v); break;
	default: pglUniform4iv(loc, 1, v); break;
	}
}

/* uniform location of gm_BaseTexture in the current shader (-1 if none) */
int gfx_base_sampler(void)
{
	return cur_prog >= 0 ? progs[cur_prog].u_tex : -1;
}

int gfx_gl_base_sampler_of(int sh)
{
	if (sh < 0 || sh >= nprogs || !progs[sh].prog)
		sh = 0;
	return progs[sh].u_tex;
}

void gfx_set_sampler(int loc, int tex)
{
	if (loc < 0)
		return;
	gfx_flush();
	PROF_SZONE_BEGIN(PZ_GLSTATE);
	if (tex > 0 && tex < MAX_TEX && pend[tex].on)
		pend_apply(tex);
	use_prog(progs[cur_prog].prog);
	Prog *p = &progs[cur_prog];
	int unit = -1;
	for (int i = 0; i < 7 && unit < 0; i++) {
		if (p->sampler_loc[i] == loc) unit = i + 1;
		else if (p->sampler_loc[i] < 0) { p->sampler_loc[i] = loc; unit = i + 1; }
	}
	if (unit < 0)
		unit = 7;
	GT("shader %d sampler %d -> unit %d, tex %d (%dx%d)", cur_prog, loc, unit, tex, TEXW(tex), TEXH(tex));
	pglUniform1i(loc, unit);
	pglActiveTexture(GL_TEXTURE0 + unit);
	bind_tex(tex);
	unit_tex[unit] = tex;
	pglActiveTexture(GL_TEXTURE0);
	PROF_SZONE_END(PZ_GLSTATE);
}


/* ---- swapped palettes
 * shd_pal_swapper looks every pixel's colour up in the palette's first column (up to 64
 * texture reads a pixel, the biggest GPU cost of a level frame on the console) and replaces
 * it with the same row of column palette_index. A sprite page is paletted (256 colours), so
 * the swap is a function of the page's colour index: the page's palette with every colour
 * swapped gives the same picture. Such a draw goes out with the default shader from a copy of
 * the page that shares its pixels and has the swapped palette (on the Vita a second GXM
 * descriptor; on the PC an expanded copy). The match, as in the shader: the first row within
 * 0.004 in RGBA (one 8-bit step in one channel); an unmatched colour stays. Patterns
 * (pattern_enabled) and alpha testing stay with the shader. */
#ifdef PT_VITA
#define PS_MAX 128
#else
#define PS_MAX 16
#endif
typedef struct {
	bool on;
	int page, paltex, cx, sx, y0, rows;
	int tex;
	unsigned last;
} PalSwap;
static PalSwap pswap[PS_MAX];
static bool ps_busy;
int g_no_palswap;

static void ps_forget(int tex)
{
	if (ps_busy)
		return;
	ps_busy = true;
	for (int i = 0; i < PS_MAX; i++) {
		PalSwap *e = &pswap[i];
		if (e->on && (e->page == tex || e->paltex == tex || e->tex == tex)) {
			e->on = false;
			if (e->tex != tex)
				gfx_tex_free(e->tex);
		}
	}
	ps_busy = false;
}

static bool tex_texel(int tex, int x, int y, uint32_t *out)
{
	if (tex <= 0 || tex >= MAX_TEX || !texs[tex].used || texs[tex].fbo || texs[tex].alias)
		return false;
	Tex *t = &texs[tex];
	if (x < 0 || y < 0 || x >= t->w || y >= t->h)
		return false;
	if (t->small_rgba) {
		*out = t->small_rgba[(size_t)y * t->w + x];
		return true;
	}
#ifdef PT_VITA
	if (!t->gdata)
		return false;
	size_t stride = ((size_t)t->w + 7) & ~(size_t)7;   /* vitaGL's linear layout */
	if (t->pal)
		*out = ((const uint32_t *)t->pal)[((const uint8_t *)t->gdata)[(size_t)y * stride + x]];
	else
		*out = ((const uint32_t *)t->gdata)[(size_t)y * stride + x];
	return true;
#else
	if (t->pc_idx) {
		*out = t->pc_pal[t->pc_idx[(size_t)y * t->w + x]];
		return true;
	}
	return false;
#endif
}

static const uint32_t *page_palette(int tex)
{
	Tex *t = &texs[tex];
	if (t->alias || t->fbo)
		return NULL;
#ifdef PT_VITA
	return t->gdata && !t->small_rgba ? t->pal : NULL;
#else
	return t->pc_idx ? t->pc_pal : NULL;
#endif
}

static bool ushadow_get(const Prog *p, GLint loc, float *v, int n)
{
	for (int i = 0; i < p->nushadow; i++)
		if (p->ushadow[i].loc == loc) {
			memcpy(v, p->ushadow[i].v, (size_t)n * sizeof(float));
			return true;
		}
	return false;
}

/* a copy of page `page` drawn with palette `pal` */
static int ps_alias_create(int page, const uint32_t *pal)
{
#ifdef PT_VITA
	for (int i = 1; i < MAX_TEX; i++) {
		if (texs[i].used)
			continue;
		Tex *t = &texs[i];
		memset(t, 0, sizeof(*t));
		t->used = true;
		t->alias = true;
		t->w = texs[page].w;
		t->h = texs[page].h;
		glGenTextures(1, &t->tex);
		glBindTexture(GL_TEXTURE_2D, t->tex);
		/* an 8x8 P8 texture gives the copy its own palette (owned like a page's, see
		 * gfx_tex_create_p8) and a slot; its descriptor is then replaced by the page's with
		 * that palette. glDeleteTextures frees only the 8x8 data, never the page's. */
		static const uint8_t dummy[64];
		glColorTable(GL_COLOR_TABLE, GL_RGBA, 256, GL_RGBA, GL_UNSIGNED_BYTE, pal);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_COLOR_INDEX8_EXT, 8, 8, 0, GL_RED, GL_UNSIGNED_BYTE, dummy);
		t->pal = color_table;
		color_table = NULL;
		SceGxmTexture *ag = vglGetGxmTexture(GL_TEXTURE_2D);
		glBindTexture(GL_TEXTURE_2D, texs[page].tex);
		SceGxmTexture desc = *vglGetGxmTexture(GL_TEXTURE_2D);
		sceGxmTextureSetPalette(&desc, t->pal);
		*ag = desc;
		t->filter = texs[page].filter;
		GT("tex create %d: swapped-palette copy of page %d", i, page);
		batch_tex = -1;
		return i;
	}
	return 0;
#else
	int t = p8_expand(texs[page].w, texs[page].h, pal, texs[page].pc_idx);
	if (t > 0)
		texs[t].alias = true;
	return t;
#endif
}

/* debug (PC PT_PALSWAP_WHY): why a draw stayed with the shader, once per reason and texture */
int g_palswap_why;
static bool ps_why(const char *why, int tex)
{
	if (g_palswap_why) {
		static char seen[8][MAX_TEX];
		int r = (int)(strlen(why) % 8);
		if (!seen[r][tex]) {
			seen[r][tex] = 1;
			fprintf(stderr, "[palswap] %s (tex %d, %dx%d)\n", why, tex, texs[tex].w, texs[tex].h);
		}
	}
	return false;
}

static bool palswap_try(void)
{
	if (ps_busy || g_no_palswap || cur_prog <= 0 || !progs[cur_prog].palswap || atest_on || g_bench_mode)
		return false;
	int bt = batch_tex;
	if (bt <= 0 || bt >= MAX_TEX || !texs[bt].used)
		return false;
	const uint32_t *ppal = page_palette(bt);
	if (!ppal)
		return ps_why("page not paletted", bt);
	Prog *p = &progs[cur_prog];
	float uvs[4], ts[2], idx[1], pat[1] = { 0 };
	if (!ushadow_get(p, p->pal_uvs, uvs, 4) || !ushadow_get(p, p->pal_texel, ts, 2) ||
	    !ushadow_get(p, p->pal_index, idx, 1))
		return ps_why("uniforms unknown", bt);
	if (p->pal_pattern >= 0 && ushadow_get(p, p->pal_pattern, pat, 1) && pat[0] >= 0.5f)
		return ps_why("pattern", bt);
	int paltex = 0;
	for (int i = 0; i < 7; i++)
		if (p->sampler_loc[i] == p->pal_sampler)
			paltex = unit_tex[i + 1];
	if (paltex <= 0 || paltex >= MAX_TEX || !texs[paltex].used || ts[1] <= 0)
		return ps_why("no palette texture", bt);
	int PW = texs[paltex].w, PH = texs[paltex].h;
	float rf = floorf((uvs[3] - uvs[1]) / ts[1] + 0.99f);
	int rows = rf < 0 ? 0 : rf > 64 ? 64 : (int)rf;
	int cx = (int)floorf(uvs[0] * PW + 0.25f);
	int sx = (int)floorf((uvs[0] + ts[0] * idx[0]) * PW + 0.25f);
	int y0 = (int)floorf(uvs[1] * PH + 0.25f);

	PalSwap *e = NULL;
	for (int i = 0; i < PS_MAX && !e; i++)
		if (pswap[i].on && pswap[i].page == bt && pswap[i].paltex == paltex && pswap[i].cx == cx &&
		    pswap[i].sx == sx && pswap[i].y0 == y0 && pswap[i].rows == rows)
			e = &pswap[i];
	if (!e) {
		/* the palette's rows: the colour to find and its replacement */
		uint32_t from[64], to[64];
		for (int k = 0; k < rows; k++) {
			int y = (int)floorf((uvs[1] + k * ts[1]) * PH + 0.25f);
			if (!tex_texel(paltex, cx, y, &from[k]) || !tex_texel(paltex, sx, y, &to[k]))
				return ps_why("palette texture unreadable", paltex);
		}
		(void)y0;
		uint32_t np[256];
		for (int c = 0; c < 256; c++) {
			uint32_t s = ppal[c];
			np[c] = s;
			for (int k = 0; k < rows; k++) {
				int d2 = 0;
				for (int sh = 0; sh < 32; sh += 8) {
					int d = (int)((s >> sh) & 255) - (int)((from[k] >> sh) & 255);
					d2 += d * d;
				}
				if (d2 <= 1) {   /* distance <= 0.004 */
					np[c] = to[k];
					break;
				}
			}
		}
		/* a free entry, else the least recently used */
		int slot = -1;
		for (int i = 0; i < PS_MAX && slot < 0; i++)
			if (!pswap[i].on)
				slot = i;
		if (slot < 0) {
			slot = 0;
			for (int i = 1; i < PS_MAX; i++)
				if (pswap[i].last < pswap[slot].last)
					slot = i;
			ps_busy = true;
			pswap[slot].on = false;
			gfx_tex_free(pswap[slot].tex);
			ps_busy = false;
		}
		/* the batch is held aside while the copy is made (texture creation flushes) */
		int n = nverts, prim = batch_prim;
		GfxVert *held = malloc((size_t)n * sizeof(GfxVert));
		if (!held)
			return false;
		memcpy(held, verts, (size_t)n * sizeof(GfxVert));
		nverts = 0;
		ps_busy = true;
		int at = ps_alias_create(bt, np);
		ps_busy = false;
		memcpy(verts, held, (size_t)n * sizeof(GfxVert));
		free(held);
		nverts = n;
		batch_prim = prim;
		batch_tex = bt;
		if (at <= 0)
			return false;
		e = &pswap[slot];
		*e = (PalSwap){ true, bt, paltex, cx, sx, y0, rows, at, 0 };
		g_gfx_stats.swap_made++;
	}
	e->last = px_frame;
	g_gfx_stats.swap_draws++;
	/* the batch itself, from the copy with the default shader */
	int oprog = cur_prog;
	ps_busy = true;
	cur_prog = 0;
	batch_tex = e->tex;
	gfx_flush();
	cur_prog = oprog;
	use_prog(progs[oprog].prog);
	batch_tex = bt;
	ps_busy = false;
	return true;
}

/* ---- palette-swap cache
 * Pizza Tower draws its characters with shd_pal_swapper, which searches the palette rows for
 * every pixel's colour: up to 64 texture reads a pixel. In a level the sprites are small; the
 * rank screen draws Peppino and the rank letter at almost full screen, which kept the console's
 * GPU busy for ~27 ms a frame. A large sprite drawn with such a program (one quad, blending on)
 * is shaded once into a texture of its own, and drawn from there with the default shader:
 * output = shaded texel * vertex colour either way, so the vertex colour is not part of the
 * key and fades still hit. Key: program, sprite page, texture rectangle, the program's
 * uniform values and its sampler textures. Sources that are render targets (whose contents
 * change) are never cached. */
#define PC_MAX 16
#define PC_BYTES_MAX (12u << 20)
#define PC_MIN_TEXELS (256 * 256)
#define PC_MAX_DIM 1024
#define PC_IDLE_FRAMES 600
typedef struct {
	bool on;
	uint32_t key;
	int prog, src[8];
	float uv[4];
	int tex, w, h;
	unsigned last;
} PalCache;
static PalCache pcache[PC_MAX];
static unsigned pc_bytes;
static bool pc_busy;
int g_no_palcache;

static void pc_drop(PalCache *e)
{
	if (!e->on)
		return;
	e->on = false;
	pc_bytes -= (unsigned)e->w * e->h * 4;
	gfx_tex_free(e->tex);
}

static void pc_forget(int tex)
{
	if (pc_busy)
		return;
	for (int i = 0; i < PC_MAX; i++) {
		PalCache *e = &pcache[i];
		if (!e->on || e->tex == tex)
			continue;
		for (int k = 0; k < 8; k++)
			if (e->src[k] == tex) {
				pc_drop(e);
				break;
			}
	}
}

static void pc_age(void)
{
	for (int i = 0; i < PC_MAX; i++)
		if (pcache[i].on && px_frame - pcache[i].last > PC_IDLE_FRAMES)
			pc_drop(&pcache[i]);
}

static uint32_t fnv(uint32_t h, const void *d, size_t n)
{
	const uint8_t *b = d;
	for (size_t i = 0; i < n; i++)
		h = (h ^ b[i]) * 16777619u;
	return h;
}

static bool pc_try(void)
{
	if (pc_busy || g_no_palcache || batch_prim != GFX_TRIANGLES || nverts != 6 || cur_prog <= 0 ||
	    !progs[cur_prog].cacheable || blend_state[0] != 1 || atest_on || !cmask_all || g_bench_mode)
		return false;
	int bt = batch_tex;
	if (bt <= 0 || bt >= MAX_TEX || !texs[bt].used || texs[bt].fbo)
		return false;
	Prog *p = &progs[cur_prog];
	int src[8] = { bt };
	for (int i = 0; i < 7; i++) {
		int s = p->sampler_loc[i] >= 0 ? unit_tex[i + 1] : 0;
		if (s > 0 && s < MAX_TEX && texs[s].used && texs[s].fbo)
			return false;
		src[i + 1] = s;
	}
	float uv[4] = { 1e9f, 1e9f, -1e9f, -1e9f };
	for (int i = 0; i < 6; i++) {
		uv[0] = fminf(uv[0], verts[i].u);
		uv[1] = fminf(uv[1], verts[i].v);
		uv[2] = fmaxf(uv[2], verts[i].u);
		uv[3] = fmaxf(uv[3], verts[i].v);
	}
	int tw = (int)lrintf((uv[2] - uv[0]) * texs[bt].w), th = (int)lrintf((uv[3] - uv[1]) * texs[bt].h);
	if (tw <= 0 || th <= 0 || tw * th < PC_MIN_TEXELS || tw > PC_MAX_DIM || th > PC_MAX_DIM)
		return false;

	uint32_t key = 2166136261u;
	key = fnv(key, &cur_prog, sizeof cur_prog);
	key = fnv(key, src, sizeof src);
	key = fnv(key, uv, sizeof uv);
	for (int i = 0; i < p->nushadow; i++)
		key = fnv(key, &p->ushadow[i], sizeof p->ushadow[i]);

	GfxVert saved[6];
	memcpy(saved, verts, sizeof saved);
	nverts = 0;
	int prim = batch_prim;

	PalCache *e = NULL;
	for (int i = 0; i < PC_MAX && !e; i++)
		if (pcache[i].on && pcache[i].key == key && pcache[i].prog == cur_prog &&
		    memcmp(pcache[i].src, src, sizeof src) == 0 && memcmp(pcache[i].uv, uv, sizeof uv) == 0)
			e = &pcache[i];
	if (e) {
		g_gfx_stats.pal_hits++;
	} else {
		/* room for it: least recently used entries go first */
		unsigned need = (unsigned)tw * th * 4;
		for (;;) {
			int nfree = -1, lru = -1;
			for (int i = 0; i < PC_MAX; i++) {
				if (!pcache[i].on) { if (nfree < 0) nfree = i; }
				else if (lru < 0 || pcache[i].last < pcache[lru].last) lru = i;
			}
			if (nfree >= 0 && pc_bytes + need <= PC_BYTES_MAX) {
				e = &pcache[nfree];
				break;
			}
			if (lru < 0)
				break;
			pc_drop(&pcache[lru]);
		}
		int ct = e ? gfx_target_create(tw, th) : 0;
		if (!ct) {
			memcpy(verts, saved, sizeof saved);
			nverts = 6;
			batch_tex = bt;
			batch_prim = prim;
			return false;
		}
		g_gfx_stats.pal_misses++;
		pc_busy = true;
		/* shade the rectangle 1:1 into the new texture, vertex colour white */
		int ot = cur_target, ow = target_w, oh = target_h, ovp[4], oblend[5], ofilter = filter_linear;
		float oproj[16];
		memcpy(ovp, vp, sizeof ovp);
		memcpy(oproj, proj, sizeof oproj);
		memcpy(oblend, blend_state, sizeof oblend);
		gfx_set_target(ct, tw, th);
		gfx_set_projection(0, 0, (float)tw, (float)th);
		gfx_set_blend(false, oblend[1], oblend[2], oblend[3], oblend[4]);
		filter_linear = 0;
		float X[2] = { 0, (float)tw }, Y[2] = { 0, (float)th };
		float U[2] = { uv[0], uv[2] }, V[2] = { uv[1], uv[3] };
		static const int corner[6][2] = { { 0, 0 }, { 1, 0 }, { 0, 1 }, { 1, 0 }, { 1, 1 }, { 0, 1 } };
		for (int i = 0; i < 6; i++) {
			int cx = corner[i][0], cy = corner[i][1];
			verts[i] = (GfxVert){ X[cx], Y[cy], U[cx], V[cy], 0xffffffffu };
		}
		nverts = 6;
		batch_tex = bt;
		batch_prim = GFX_TRIANGLES;
		gfx_flush();
		gfx_set_target(ot, ow, oh);
		restore_viewport(ovp);
		memcpy(proj, oproj, sizeof proj);
		proj_stamp++;
		gfx_set_blend(oblend[0] == 1, oblend[1], oblend[2], oblend[3], oblend[4]);
		filter_linear = ofilter;
		pc_busy = false;
		e->on = true;
		e->key = key;
		e->prog = cur_prog;
		memcpy(e->src, src, sizeof src);
		memcpy(e->uv, uv, sizeof uv);
		e->tex = ct;
		e->w = tw;
		e->h = th;
		pc_bytes += need;
	}
	e->last = px_frame;

	/* the sprite itself, from the cached texture with the default shader */
	float su = (float)e->w / texs[e->tex].w / (uv[2] - uv[0]);
	float sv = (float)e->h / texs[e->tex].h / (uv[3] - uv[1]);
	for (int i = 0; i < 6; i++) {
		saved[i].u = (saved[i].u - uv[0]) * su;
		saved[i].v = (saved[i].v - uv[1]) * sv;
	}
	int oprog = cur_prog;
	pc_busy = true;
	cur_prog = 0;
	memcpy(verts, saved, sizeof saved);
	nverts = 6;
	batch_tex = e->tex;
	batch_prim = prim;
	gfx_flush();
	cur_prog = oprog;
	use_prog(progs[oprog].prog);
	batch_tex = bt;
	pc_busy = false;
	return true;
}
