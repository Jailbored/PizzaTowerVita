/* PC frontend: SDL2 window, OpenGL 2.1, keyboard, 60 fps pacing.
 *
 * usage: pizzatower <game dir> [--save DIR] [--scale N] [--frames N] [--windowed]
 *                   [--key CODE@FRAME[+HOLD]]... [--shot FRAME:file.bmp]...
 * --frames quits after N frames; --key and --shot script a run for testing,
 * as do --goto ROOM@FRAME, --destroy OBJECT@FRAME and --create OBJECT@FRAME:X,Y.
 */
#include "audio.h"
#include "builtins.h"
#include "gfx.h"
#include "prof.h"
#include "testact.h"

#include <SDL.h>

static SDL_Window *win;
static SDL_GLContext gl_ctx;

/* the frame's present and the render thread's start (PT_RENDER_THREAD=1, gfx_mt.c) */
static void sdl_present(void) { SDL_GL_SwapWindow(win); }
static void rt_init(void) { SDL_GL_MakeCurrent(win, gl_ctx); }
static bool force_windowed;
static bool sound_mute;

static void sound_cb(void *ud, Uint8 *stream, int len)
{
	(void)ud;
	audio_mix((int16_t *)stream, len / 4);
	if (sound_mute)
		memset(stream, 0, (size_t)len);
}

/* Sound from pt.snd (made by runtime/sndconv.py) next to data.win. Scripted test runs mix it
 * without output (PT_SOUND=1 makes them audible); PT_NO_SOUND=1 turns sound off. */
static void start_sound(bool scripted)
{
	if (getenv("PT_NO_SOUND"))
		return;
	char path[1024];
	snprintf(path, sizeof(path), "%s/pt.snd", g_game_dir);
	if (!audio_init(path)) {
		fprintf(stderr, "audio: %s not loaded (make it with runtime/sndconv.py), no sound\n", path);
		return;
	}
	if (SDL_InitSubSystem(SDL_INIT_AUDIO) != 0) {
		fprintf(stderr, "audio: %s, no sound\n", SDL_GetError());
		audio_shutdown();
		return;
	}
	SDL_AudioSpec want, have;
	memset(&want, 0, sizeof(want));
	want.freq = AUDIO_RATE;
	want.format = AUDIO_S16SYS;
	want.channels = 2;
	want.samples = 1024;
	want.callback = sound_cb;
	SDL_AudioDeviceID dev = SDL_OpenAudioDevice(NULL, 0, &want, &have, 0);
	if (!dev) {
		fprintf(stderr, "audio: %s, no sound\n", SDL_GetError());
		audio_shutdown();
		return;
	}
	sound_mute = scripted && !getenv("PT_SOUND");
	if (getenv("PT_SOUND_BAKEDUMP"))   /* tests: write each bake to this folder */
		audio_set_bake_dump(getenv("PT_SOUND_BAKEDUMP"));
	audio_start_io_thread(0);
	SDL_PauseAudioDevice(dev, 0);
}

static void plat_window_size(int w, int h)
{
	if (getenv("PT_WIN_SIZE"))   /* debug size kept (see main) */
		return;
	if (w > 0 && h > 0 && (!g_fullscreen || force_windowed)) {
		SDL_SetWindowSize(win, w, h);
		SDL_SetWindowPosition(win, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED);
	}
}

static void plat_fullscreen(bool on)
{
	g_fullscreen = on;
	if (force_windowed)
		return;   /* the game believes it is fullscreen; the window stays */
	SDL_SetWindowFullscreen(win, on ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0);
	g_fullscreen = on;
}

/* SDL key -> GameMaker virtual key code(s) */
static int vk_from_sdl(SDL_Keycode k, int *second)
{
	*second = -1;
	if (k >= SDLK_a && k <= SDLK_z) return 'A' + (k - SDLK_a);
	if (k >= SDLK_0 && k <= SDLK_9) return '0' + (k - SDLK_0);
	if (k >= SDLK_F1 && k <= SDLK_F12) return 112 + (k - SDLK_F1);
	if (k >= SDLK_KP_1 && k <= SDLK_KP_9) return 97 + (k - SDLK_KP_1);
	switch (k) {
	case SDLK_KP_0: return 96;
	case SDLK_LEFT: return 37;
	case SDLK_UP: return 38;
	case SDLK_RIGHT: return 39;
	case SDLK_DOWN: return 40;
	case SDLK_RETURN: case SDLK_KP_ENTER: return 13;
	case SDLK_ESCAPE: return 27;
	case SDLK_SPACE: return 32;
	case SDLK_BACKSPACE: return 8;
	case SDLK_TAB: return 9;
	case SDLK_LSHIFT: *second = 160; return 16;
	case SDLK_RSHIFT: *second = 161; return 16;
	case SDLK_LCTRL: *second = 162; return 17;
	case SDLK_RCTRL: *second = 163; return 17;
	case SDLK_LALT: *second = 164; return 18;
	case SDLK_RALT: *second = 165; return 18;
	case SDLK_PAGEUP: return 33;
	case SDLK_PAGEDOWN: return 34;
	case SDLK_END: return 35;
	case SDLK_HOME: return 36;
	case SDLK_INSERT: return 45;
	case SDLK_DELETE: return 46;
	case SDLK_PAUSE: return 19;
	default: return -1;
	}
}

static void save_shot(const char *path)
{
	int w = g_win_w, h = g_win_h;
	uint8_t *px = malloc((size_t)w * h * 4);
	gfx_read_screen(w, h, px);
	SDL_Surface *s = SDL_CreateRGBSurfaceWithFormatFrom(px, w, h, 32, w * 4, SDL_PIXELFORMAT_ABGR8888);
	if (s) {
		SDL_SaveBMP(s, path);
		SDL_FreeSurface(s);
		fprintf(stderr, "saved %s\n", path);
	}
	free(px);
}

/* Game controllers fill GameMaker's XInput-style slots 0-3. */
static SDL_GameController *pads[4];

static int pad_slot_of(SDL_JoystickID id)
{
	for (int i = 0; i < 4; i++)
		if (pads[i] && SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(pads[i])) == id)
			return i;
	return -1;
}

static void pad_open(int device)
{
	SDL_GameController *c = SDL_GameControllerOpen(device);
	if (!c)
		return;
	SDL_JoystickID id = SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(c));
	if (pad_slot_of(id) >= 0) {
		SDL_GameControllerClose(c);   /* already open (SDL reports pads present at startup twice) */
		return;
	}
	for (int i = 0; i < 4; i++)
		if (!pads[i]) {
			pads[i] = c;
			input_pad_connect(i, true);
			fprintf(stderr, "gamepad %d: %s\n", i, SDL_GameControllerName(c));
			return;
		}
	SDL_GameControllerClose(c);
}

static void pad_close(SDL_JoystickID id)
{
	int s = pad_slot_of(id);
	if (s < 0)
		return;
	SDL_GameControllerClose(pads[s]);
	pads[s] = NULL;
	input_pad_connect(s, false);
	fprintf(stderr, "gamepad %d removed\n", s);
}

static void pad_rumble(int slot, double l, double r)
{
	if (slot >= 0 && slot < 4 && pads[slot])
		SDL_GameControllerRumble(pads[slot], (Uint16)(l * 65535), (Uint16)(r * 65535), 1000);
}

static int gp_from_sdl_button(int b)
{
	switch (b) {
	case SDL_CONTROLLER_BUTTON_A: return 32769;              /* gp_face1 */
	case SDL_CONTROLLER_BUTTON_B: return 32770;
	case SDL_CONTROLLER_BUTTON_X: return 32771;
	case SDL_CONTROLLER_BUTTON_Y: return 32772;
	case SDL_CONTROLLER_BUTTON_LEFTSHOULDER: return 32773;   /* gp_shoulderl */
	case SDL_CONTROLLER_BUTTON_RIGHTSHOULDER: return 32774;
	case SDL_CONTROLLER_BUTTON_BACK: return 32777;           /* gp_select */
	case SDL_CONTROLLER_BUTTON_START: return 32778;
	case SDL_CONTROLLER_BUTTON_LEFTSTICK: return 32779;
	case SDL_CONTROLLER_BUTTON_RIGHTSTICK: return 32780;
	case SDL_CONTROLLER_BUTTON_DPAD_UP: return 32781;         /* gp_padu */
	case SDL_CONTROLLER_BUTTON_DPAD_DOWN: return 32782;
	case SDL_CONTROLLER_BUTTON_DPAD_LEFT: return 32783;
	case SDL_CONTROLLER_BUTTON_DPAD_RIGHT: return 32784;
	default: return -1;
	}
}

int main(int argc, char **argv)
{
	if (argc < 2) {
		fprintf(stderr, "usage: %s <game dir> [--save DIR] [--scale N] [--frames N] "
		        "[--key CODE@FRAME[+HOLD]] [--shot FRAME:file.bmp]\n", argv[0]);
		return 1;
	}
	int scale = 1, max_frames = -1;
	struct { int key, frame, hold; } keys[64];
	int nkeys = 0;
	struct { int frame; char path[260]; } shots[32];
	int nshots = 0;
	snprintf(g_game_dir, sizeof(g_game_dir), "%s", argv[1]);
	snprintf(g_save_dir, sizeof(g_save_dir), "%s", argv[1]);
	static TestAct acts[TESTACT_MAX];   /* static: 256 of them are too big for a thread stack */
	int nacts = 0;
	for (int i = 2; i < argc; i++) {
		if (strcmp(argv[i], "--levelselect") == 0)
			g_lsel_enabled = true;   /* boot into the level select (levelselect.c) */
		else if (strcmp(argv[i], "--save") == 0 && i + 1 < argc)
			snprintf(g_save_dir, sizeof(g_save_dir), "%s", argv[++i]);
		else if (strcmp(argv[i], "--pack") == 0 && i + 1 < argc)
			g_pack_path = argv[++i];
		else if (strcmp(argv[i], "--windowed") == 0)
			force_windowed = true;
		else if (strcmp(argv[i], "--scale") == 0 && i + 1 < argc)
			scale = atoi(argv[++i]);
		else if (strcmp(argv[i], "--frames") == 0 && i + 1 < argc)
			max_frames = atoi(argv[++i]);
		else if (strcmp(argv[i], "--key") == 0 && i + 1 < argc && nkeys < 64) {
			int k = 0, f = 0, h = 1;
			sscanf(argv[++i], "%d@%d+%d", &k, &f, &h);
			keys[nkeys].key = k;
			keys[nkeys].frame = f;
			keys[nkeys].hold = h > 0 ? h : 1;
			nkeys++;
		} else if (strcmp(argv[i], "--shot") == 0 && i + 1 < argc && nshots < 32) {
			const char *a = argv[++i];
			shots[nshots].frame = atoi(a);
			const char *c = strchr(a, ':');
			snprintf(shots[nshots].path, sizeof(shots[nshots].path), "%s", c ? c + 1 : "shot.bmp");
			nshots++;
		} else if (testact_parse(argc, argv, &i, acts, &nacts)) {
		}
	}
	if (scale < 1)
		scale = 1;

	char path[1024];
	snprintf(path, sizeof(path), "%s/data.win", g_game_dir);
	if (getenv("PT_PROFILE_SAMPLE"))   /* the sampling profiler */
		prof_sample_start();
	if (getenv("PT_PROFILE")) {
		g_prof_on = true;
		if (atoi(getenv("PT_PROFILE")) > 1)
			g_prof_interval = atoi(getenv("PT_PROFILE"));
	}
	if (getenv("PT_TEX_BUDGET"))
		g_tex_budget = (size_t)atoi(getenv("PT_TEX_BUDGET")) << 20;
	if (getenv("PT_TEX_SOFT"))
		g_tex_soft_budget = (size_t)atoi(getenv("PT_TEX_SOFT")) << 20;
	if (getenv("PT_TEX_IDLE"))
		g_tex_idle_frames = (uint32_t)atoi(getenv("PT_TEX_IDLE"));
	GameData *gd = data_load(path);
	if (!gd)
		return 1;

	/* Scripted test runs (--frames, --key, --shot or test actions) and PT_NO_PAD=1 ignore game
	 * controllers: the window can pop up while the user is playing something else with theirs.
	 * A normal run (no script) still uses them. */
	bool no_pads = max_frames >= 0 || nkeys > 0 || nshots > 0 || nacts > 0 || getenv("PT_NO_PAD");
	if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_TIMER | (no_pads ? 0 : SDL_INIT_GAMECONTROLLER)) != 0) {
		fprintf(stderr, "SDL_Init: %s\n", SDL_GetError());
		return 1;
	}
	SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 2);
	SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 1);
	SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
	int w, h;
	draw_initial_size(gd, &w, &h);
	/* debug: PT_WIN_SIZE=WxH opens the window at that size (960x544 draws like the Vita) */
	if (getenv("PT_WIN_SIZE") && sscanf(getenv("PT_WIN_SIZE"), "%dx%d", &w, &h) == 2)
		scale = 1;
	win = SDL_CreateWindow("Pizza Tower", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, w * scale, h * scale,
	                       SDL_WINDOW_OPENGL | SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI);
	if (!win) {
		fprintf(stderr, "SDL_CreateWindow: %s\n", SDL_GetError());
		return 1;
	}
	SDL_GLContext ctx = SDL_GL_CreateContext(win);
	if (!ctx) {
		fprintf(stderr, "SDL_GL_CreateContext: %s\n", SDL_GetError());
		return 1;
	}
	SDL_GL_SetSwapInterval(0);
	if (!gfx_init())
		return 1;
	gl_ctx = ctx;
	gfx_mt_set_present(sdl_present);
	if (getenv("PT_FRAMES_AHEAD"))
		g_frames_ahead = atoi(getenv("PT_FRAMES_AHEAD"));
	if (getenv("PT_RENDER_THREAD")) {
		SDL_GL_MakeCurrent(win, NULL);   /* the context moves to the render thread */
		if (!gfx_mt_start(rt_init, sdl_present))
			SDL_GL_MakeCurrent(win, ctx);
	}
	SDL_GL_GetDrawableSize(win, &g_win_w, &g_win_h);
	g_plat_window_size = plat_window_size;
	g_plat_fullscreen = plat_fullscreen;
	input_pad_set_rumble(pad_rumble);

	start_sound(max_frames >= 0 || nkeys > 0 || nshots > 0 || nacts > 0);

	rng_seed((uint32_t)SDL_GetTicks());
	if (getenv("PT_SEED")) {   /* debug: repeatable runs */
		extern int g_rng_fixed;
		g_rng_fixed = 1;
		rng_seed((uint32_t)atoi(getenv("PT_SEED")));
	}
	VM *vm = vm_new(gd);
	/* PT_CODE: a code file (pt_code.dll) made by ptconvert --code from this data.win */
	if (getenv("PT_CODE"))
		aot_load(gd, gd->datawin_size, getenv("PT_CODE"));
	extern VM *g_vm_for_log;
	g_vm_for_log = vm;
	game_start(vm);

	uint64_t freq = SDL_GetPerformanceFrequency();
	uint64_t next = SDL_GetPerformanceCounter();
	uint64_t stat_t0 = next, stat_work = 0;
	int stat_frames = 0;
	int last_room = vm->room;
	bool quit = false;
	for (int frame = 0; !quit && !vm->game_end; frame++) {
		SDL_Event ev;
		while (SDL_PollEvent(&ev)) {
			if (ev.type == SDL_QUIT) {
				quit = true;
			} else if ((ev.type == SDL_KEYDOWN || ev.type == SDL_KEYUP) && !ev.key.repeat) {
				int second;
				int vk = vk_from_sdl(ev.key.keysym.sym, &second);
				bool down = ev.type == SDL_KEYDOWN;
				if (vk >= 0) input_set_key(vk, down);
				if (second >= 0) input_set_key(second, down);
				if (down && ev.key.keysym.sym == SDLK_RETURN && (ev.key.keysym.mod & KMOD_ALT))
					plat_fullscreen(!g_fullscreen);
			} else if (ev.type == SDL_MOUSEBUTTONDOWN && ev.button.button == SDL_BUTTON_LEFT) {
				int ww, wh;
				SDL_GetWindowSize(SDL_GetWindowFromID(ev.button.windowID), &ww, &wh);
				if (ww > 0 && wh > 0)
					input_mouse_press((double)ev.button.x / ww, (double)ev.button.y / wh);
			} else if (ev.type == SDL_CONTROLLERDEVICEADDED) {
				if (!no_pads)
					pad_open(ev.cdevice.which);
			} else if (ev.type == SDL_CONTROLLERDEVICEREMOVED) {
				pad_close(ev.cdevice.which);
			} else if (ev.type == SDL_CONTROLLERBUTTONDOWN || ev.type == SDL_CONTROLLERBUTTONUP) {
				int slot = pad_slot_of(ev.cbutton.which);
				int gp = gp_from_sdl_button(ev.cbutton.button);
				if (slot >= 0 && gp >= 0)
					input_pad_button(slot, gp, ev.type == SDL_CONTROLLERBUTTONDOWN);
			} else if (ev.type == SDL_CONTROLLERAXISMOTION) {
				int slot = pad_slot_of(ev.caxis.which);
				double v = ev.caxis.value / 32767.0;
				if (v < -1) v = -1;
				if (slot < 0)
					continue;
				switch (ev.caxis.axis) {
				case SDL_CONTROLLER_AXIS_LEFTX: input_pad_axis(slot, 32785, v); break;
				case SDL_CONTROLLER_AXIS_LEFTY: input_pad_axis(slot, 32786, v); break;
				case SDL_CONTROLLER_AXIS_RIGHTX: input_pad_axis(slot, 32787, v); break;
				case SDL_CONTROLLER_AXIS_RIGHTY: input_pad_axis(slot, 32788, v); break;
				/* triggers act as gp_shoulderlb / gp_shoulderrb buttons */
				case SDL_CONTROLLER_AXIS_TRIGGERLEFT: input_pad_button(slot, 32775, v > 0.5); break;
				case SDL_CONTROLLER_AXIS_TRIGGERRIGHT: input_pad_button(slot, 32776, v > 0.5); break;
				}
			}
		}
		for (int k = 0; k < nkeys; k++) {
			if (frame == keys[k].frame)
				input_set_key(keys[k].key, true);
			if (frame == keys[k].frame + keys[k].hold)
				input_set_key(keys[k].key, false);
		}
		SDL_GL_GetDrawableSize(win, &g_win_w, &g_win_h);

		testact_frame(vm, frame, acts, nacts);
		/* debug: PT_DRAW_LOG=<frame> logs every draw of that frame with its size */
		g_draw_log = getenv("PT_DRAW_LOG") && frame == atoi(getenv("PT_DRAW_LOG")) ? 100000 : 0;
		/* debug: PT_BENCH_MODE=<n> draws the way the Vita bench mode n does (gfx_gl.c) */
		if (getenv("PT_BENCH_MODE"))
			g_bench_mode = atoi(getenv("PT_BENCH_MODE"));
		g_no_pend = getenv("PT_NO_PEND") != NULL;   /* debug: deferred fills off */
		g_no_palcache = getenv("PT_NO_PALCACHE") != NULL;   /* debug: palette cache off */
		{
			extern int g_no_palswap;
			g_no_palswap = getenv("PT_NO_PALSWAP") != NULL;   /* debug: swapped palettes off */
			extern int g_palswap_why;
			g_palswap_why = getenv("PT_PALSWAP_WHY") != NULL;
		}
		uint64_t t0 = SDL_GetPerformanceCounter();
		game_frame(vm);
		stat_work += SDL_GetPerformanceCounter() - t0;
		input_end_frame();
		for (int s = 0; s < nshots; s++)
			if (shots[s].frame == frame)
				save_shot(shots[s].path);
		if (g_prof_on)
			prof_swap_begin();
		if (g_frame_drawn)
			gfx_present();
		if (g_prof_on)
			prof_swap_end();
		prof_frame_end();

		if (vm->room != last_room) {
			fprintf(stderr, "frame %d: room -> %s\n", frame, gd->rooms[vm->room].name);
			last_room = vm->room;
		}
		if (max_frames >= 0 && frame + 1 >= max_frames)
			quit = true;

		/* stats every 5 seconds */
		stat_frames++;
		uint64_t now = SDL_GetPerformanceCounter();
		if (now - stat_t0 >= 5 * freq) {
			double secs = (double)(now - stat_t0) / freq;
			fprintf(stderr, "[perf] %.1f fps, %.2f ms work/frame, %d textures loaded (%.1f MB, %u dropped so far)\n",
			        stat_frames / secs, (double)stat_work * 1000 / freq / stat_frames, draw_pages_loaded(),
			        draw_page_bytes() / 1048576.0, g_tex_evictions);
			double nf = stat_frames;
			fprintf(stderr, "[perf] per frame: %.0f draws, %.2f Mpx, %.1f clears; fills deferred %.1f, dropped %.1f, "
			        "no-op draws skipped %.1f; palette cache %.1f hits, %.2f misses; swapped-palette draws %.1f (%u made)\n",
			        g_gfx_stats.draws / nf,
			        g_gfx_stats.pixels / 1e6 / nf,
			        g_gfx_stats.clears / nf, g_gfx_stats.fills_deferred / nf, g_gfx_stats.fills_dropped / nf,
			        g_gfx_stats.noops_skipped / nf, g_gfx_stats.pal_hits / nf, g_gfx_stats.pal_misses / nf,
			        g_gfx_stats.swap_draws / nf, g_gfx_stats.swap_made);
			extern unsigned g_gfx_targets_created, g_gfx_targets_reused;
			fprintf(stderr, "[perf] drawing surfaces: %u made, %u reused so far\n", g_gfx_targets_created, g_gfx_targets_reused);
			memset(&g_gfx_stats, 0, sizeof g_gfx_stats);
			audio_log_stats();
			stat_t0 = now;
			stat_work = 0;
			stat_frames = 0;
		}

		/* pace to room speed */
		int fps = vm->room_speed > 0 ? vm->room_speed : 60;
		next += freq / fps;
		now = SDL_GetPerformanceCounter();
		if (now > next + freq / 4) {
			next = now;   /* fell far behind: don't try to catch up */
		} else {
			while (now < next) {
				uint64_t left_ms = (next - now) * 1000 / freq;
				if (left_ms > 1)
					SDL_Delay((Uint32)(left_ms - 1));
				now = SDL_GetPerformanceCounter();
			}
		}
	}
	gfx_mt_stop();
	SDL_GL_DeleteContext(ctx);
	SDL_DestroyWindow(win);
	SDL_Quit();
	return 0;
}
