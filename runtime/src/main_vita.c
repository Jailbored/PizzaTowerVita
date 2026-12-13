/* PS Vita frontend: vitaGL, the Vita's controls as gamepad 0, files in
 * ux0:data/PizzaTower/.
 *
 * The player copies into ux0:data/PizzaTower/:
 *   data.win, the lang/ folder (and later sound/) from their own PC copy,
 *   and pt.pak made from that data.win by ptconvert on the PC.
 * Saves and log.txt are written there too.
 */
#include "audio.h"
#include "builtins.h"
#include "codefile.h"
#include "gfx.h"
#include "prof.h"
#include "testact.h"
#include "hidkeys.h"
#include <psp2/kernel/sysmem.h>

#include <malloc.h>
#include <psp2/apputil.h>
#include <psp2/audioout.h>
#include <psp2/common_dialog.h>
#include <psp2/ctrl.h>
#include <psp2/hid.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/message_dialog.h>
#include <psp2/power.h>
#include <psp2/touch.h>
#include <psp2/sysmodule.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vitaGL.h>

#define DATA_DIR "ux0:data/PizzaTower"

/* the runtime (data.win without its texture pages, the VM, rooms) lives in
 * newlib's heap; vitaGL takes most of what is left for textures */
int _newlib_heap_size_user = 200 * 1024 * 1024;

#define TEX_BUDGET_MB 96
/* video memory kept free of texture pages: vitaGL takes another ~8.5 MB after startup
 * (console: 85.9 MB free at startup, 77.4 MB a second later), and the game's surfaces
 * used ~6 MB in Bloodsauce Dungeon */
#define VRAM_RESERVE_MB 24
/* page soft limit when vitaGL's free figure can't be trusted (about what the console
 * gets: 85.9 MB free - reserve = 62 MB, rounded down) */
#define VRAM_FALLBACK_MB 56

/* log.txt: stderr becomes a buffered stream whose writer opens the file, writes at its own
 * offset and closes it again. Vita3K only commits writes on close and ignores append mode,
 * so a plain freopen'd stderr lost everything when the process was killed. fflush(stderr)
 * (log_sync) is called at checkpoints; the 16 KB buffer also flushes when full. */
static SceOff log_off;
static char log_buf[16384];

static void log_file_write(const char *data, int n)
{
	SceUID fd = sceIoOpen(DATA_DIR "/log.txt", SCE_O_WRONLY | SCE_O_CREAT, 0777);
	if (fd < 0)
		return;
	sceIoLseek(fd, log_off, SCE_SEEK_SET);
	int w = sceIoWrite(fd, data, n);
	sceIoClose(fd);
	if (w > 0)
		log_off += w;
}

/* The card writes (an open, write and close each) took tens of ms on the console, on the
 * game thread: every 2 s for the [perf] lines, at room changes and whenever the buffer
 * filled. The stream's writer now only copies into a ring; a thread on core 1 writes it out.
 * One producer at a time (the stream's lock), one consumer. */
#define LOG_RING (256 * 1024)
static char log_ring[LOG_RING];
static volatile uint32_t log_head, log_tail;   /* free-running byte counts */
static volatile int log_thread_on;

static int log_thread(SceSize args, void *argp)
{
	(void)args; (void)argp;
	for (;;) {
		uint32_t t = log_tail, h = __atomic_load_n(&log_head, __ATOMIC_ACQUIRE);
		if (h == t) {
			sceKernelDelayThread(30000);
			continue;
		}
		uint32_t at = t % LOG_RING, n = h - t;
		if (n > LOG_RING - at)
			n = LOG_RING - at;   /* up to the ring's end; the rest next time round */
		log_file_write(log_ring + at, (int)n);
		__atomic_store_n(&log_tail, t + n, __ATOMIC_RELEASE);
	}
	return 0;
}

static int log_write(void *cookie, const char *data, int n)
{
	(void)cookie;
	if (!log_thread_on) {
		log_file_write(data, n);
		return n;
	}
	int left = n;
	while (left > 0) {
		uint32_t h = log_head, t = __atomic_load_n(&log_tail, __ATOMIC_ACQUIRE);
		uint32_t space = LOG_RING - (h - t);
		if (space == 0) {   /* the card is behind by 256 KB: wait for it */
			sceKernelDelayThread(2000);
			continue;
		}
		uint32_t at = h % LOG_RING, c = (uint32_t)left;
		if (c > space)
			c = space;
		if (c > LOG_RING - at)
			c = LOG_RING - at;
		memcpy(log_ring + at, data, c);
		__atomic_store_n(&log_head, h + c, __ATOMIC_RELEASE);
		data += c;
		left -= (int)c;
	}
	return n;
}

/* waits (up to 3 s) until everything logged so far is on the card: before exiting */
static void log_drain(void)
{
	fflush(stderr);
	for (int i = 0; i < 300 && log_thread_on && log_tail != log_head; i++)
		sceKernelDelayThread(10000);
}

static void log_open(void)
{
	SceUID fd = sceIoOpen(DATA_DIR "/log.txt", SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
	if (fd >= 0)
		sceIoClose(fd);
	FILE *f = fwopen(NULL, log_write);
	if (f) {
		setvbuf(f, log_buf, _IOFBF, sizeof(log_buf));
		stderr = f;
	}
	SceUID th = sceKernelCreateThread("pt_log", log_thread, 0x10000100, 0x2000, 0, SCE_KERNEL_CPU_MASK_USER_1, NULL);
	if (th >= 0 && sceKernelStartThread(th, 0, NULL) >= 0)
		log_thread_on = 1;
}

static void log_sync(void)
{
	fflush(stderr);
}

/* shows a message box until the player closes it */
static void fatal(const char *msg)
{
	fprintf(stderr, "fatal: %s\n", msg);
	log_drain();
	SceMsgDialogUserMessageParam user;
	memset(&user, 0, sizeof(user));
	user.buttonType = SCE_MSG_DIALOG_BUTTON_TYPE_OK;
	user.msg = (const SceChar8 *)msg;
	SceMsgDialogParam p;
	sceMsgDialogParamInit(&p);
	p.mode = SCE_MSG_DIALOG_MODE_USER_MSG;
	p.userMsgParam = &user;
	if (sceMsgDialogInit(&p) >= 0) {
		while (sceMsgDialogGetStatus() == SCE_COMMON_DIALOG_STATUS_RUNNING) {
			glClearColor(0, 0, 0, 1);
			glClear(GL_COLOR_BUFFER_BIT);
			vglSwapBuffers(GL_TRUE);
		}
		sceMsgDialogTerm();
	}
	sceKernelExitProcess(0);
}

/* Debug watchdog, started when ux0:data/PizzaTower/watchdog exists: if the main loop has not
 * finished a frame for 1 s, logs which game script it is in (sampled 5 times). */
static volatile unsigned g_frames_done;

static int watchdog_thread(SceSize args, void *argp)
{
	(void)args; (void)argp;
	unsigned last = 0;
	for (;;) {
		sceKernelDelayThread(1000000);
		unsigned f = g_frames_done;
		if (f != last) {
			last = f;
			continue;
		}
		extern VM *g_vm_for_log;
		for (int i = 0; i < 5; i++) {
			int c = vm_current_code();
			const char *w = g_diag_where;
			fprintf(stderr, "[watchdog] frame %u stuck, in %s, native: %s\n", f,
			        c >= 0 && g_vm_for_log ? g_vm_for_log->data->code[c].name : "(not in a script)",
			        w ? w : "-");
			fflush(stderr);
			sceKernelDelayThread(100000);
		}
	}
	return 0;
}

/* in the vitaGL we link (vitagl.sh), but missing from the older SDK vitaGL.h */
void vglSetupRenderTargetScenesNum(uint8_t display_size, uint8_t fbo_size);

/* debug: the GPU trace (gpusync file) starts when this room is about to load */
extern int g_gpu_trace;
static char gpusync_room[128];

static void gpusync_hook(const char *name)
{
	if (gpusync_room[0] && strcmp(name, gpusync_room) != 0)
		return;
	g_gpu_trace = 120;
	fprintf(stderr, "[gpu] tracing from room %s\n", name);
	log_sync();
}

static bool file_exists(const char *path)
{
	FILE *f = fopen(path, "rb");
	if (!f)
		return false;
	fclose(f);
	return true;
}

/* Sound output. One thread mixes 512 frames at a time (10.7 ms) on the third core into a few
 * blocks ahead of time, another only hands them to the BGM port. A block that takes long to
 * mix (a room change, many sounds starting at once: 12-32 ms on the console) then uses up
 * some of what is waiting instead of leaving the output dry, which is heard as a crackle.
 * SOUND_AHEAD blocks wait (43 ms), two more are with the port; FMOD on the PC keeps 85 ms. */
#define SOUND_GRAIN 512
#define SOUND_AHEAD 4
#define SOUND_BUFS (SOUND_AHEAD + 2)
static int16_t sound_buf[SOUND_BUFS][SOUND_GRAIN * 2];
static SceUID sound_free, sound_ready;   /* semaphores: blocks to mix into, blocks to play */

static int sound_out_thread(SceSize args, void *argp)
{
	(void)args;
	int port = *(int *)argp;
	/* sceAudioOutOutput returns once its block starts playing: the next one has to be there
	 * within a block's time, or the output runs dry (counted in the [sound] log line) */
	const SceUInt64 grain_us = (SceUInt64)SOUND_GRAIN * 1000000u / AUDIO_RATE;
	for (int cur = 0, first = 1;; cur = (cur + 1) % SOUND_BUFS, first = 0) {
		SceUInt64 t0 = sceKernelGetProcessTimeWide();
		sceKernelWaitSema(sound_ready, 1, NULL);
		if (!first && sceKernelGetProcessTimeWide() - t0 > grain_us)
			audio_note_underrun();
		sceAudioOutOutput(port, sound_buf[cur]);
		if (!first)   /* the block before this one has been played */
			sceKernelSignalSema(sound_free, 1);
	}
	return 0;
}

static int sound_thread(SceSize args, void *argp)
{
	(void)args;
	(void)argp;
	int port = sceAudioOutOpenPort(SCE_AUDIO_OUT_PORT_TYPE_BGM, SOUND_GRAIN, AUDIO_RATE, SCE_AUDIO_OUT_MODE_STEREO);
	if (port < 0) {
		fprintf(stderr, "[sound] audio port not opened (0x%08x), no sound\n", (unsigned)port);
		return 0;
	}
	int vol[2] = { SCE_AUDIO_VOLUME_0DB, SCE_AUDIO_VOLUME_0DB };
	sceAudioOutSetVolume(port, SCE_AUDIO_VOLUME_FLAG_L_CH | SCE_AUDIO_VOLUME_FLAG_R_CH, vol);
	sound_free = sceKernelCreateSema("pt_sound_free", 0, SOUND_BUFS, SOUND_BUFS, NULL);
	sound_ready = sceKernelCreateSema("pt_sound_ready", 0, 0, SOUND_BUFS, NULL);
	/* before the mixer on the same core: it only wakes to pass a block on */
	SceUID th = sceKernelCreateThread("pt_sound_out", sound_out_thread, 64, 0x2000, 0, SCE_KERNEL_CPU_MASK_USER_2, NULL);
	if (sound_free < 0 || sound_ready < 0 || th < 0 || sceKernelStartThread(th, sizeof port, &port) < 0) {
		fprintf(stderr, "[sound] output thread not started, no sound\n");
		return 0;
	}
	for (int cur = 0;; cur = (cur + 1) % SOUND_BUFS) {
		sceKernelWaitSema(sound_free, 1, NULL);
		audio_mix(sound_buf[cur], SOUND_GRAIN);
		sceKernelSignalSema(sound_ready, 1);
	}
	return 0;
}

/* pt.snd (made on the PC by runtime/sndconv.py from the game's FMOD banks) */
static void start_sound(void)
{
	if (!file_exists(DATA_DIR "/pt.snd")) {
		fprintf(stderr, "[sound] pt.snd not found, no sound\n");
		return;
	}
	if (file_exists(DATA_DIR "/nosound")) {
		fprintf(stderr, "[sound] off (nosound)\n");
		return;
	}
	if (!audio_init(DATA_DIR "/pt.snd")) {
		fprintf(stderr, "[sound] pt.snd could not be loaded (old or damaged? make it again), no sound\n");
		return;
	}
	struct mallinfo mi = mallinfo();
	fprintf(stderr, "[sound] pt.snd loaded; heap: %u KB in use, %u KB never used\n", (unsigned)(mi.uordblks / 1024),
	        (unsigned)((_newlib_heap_size_user - (int)mi.arena) / 1024));
	/* the loader shares the second core with the texture page loader; the mixer has the third.
	 * The game keeps the first core to itself (unpinned, the kernel could move it onto the
	 * mixer's core and back). */
	int aff = sceKernelChangeThreadCpuAffinityMask(sceKernelGetThreadId(), SCE_KERNEL_CPU_MASK_USER_0);
	if (aff < 0)
		fprintf(stderr, "[sound] main thread not pinned to core 0 (0x%08x)\n", (unsigned)aff);
	if (file_exists(DATA_DIR "/bakedump"))   /* tests: bakes into the data folder */
		audio_set_bake_dump(DATA_DIR);
	audio_start_io_thread(SCE_KERNEL_CPU_MASK_USER_1);
	SceUID th = sceKernelCreateThread("pt_sound", sound_thread, 65, 0x8000, 0, SCE_KERNEL_CPU_MASK_USER_2, NULL);
	if (th >= 0)
		sceKernelStartThread(th, 0, NULL);
	else {
		fprintf(stderr, "[sound] thread not created (0x%08x), no sound\n", (unsigned)th);
		audio_shutdown();
	}
}

/* Vita buttons -> GameMaker gp_* constants. Read with sceCtrlPeekBufferPositiveExt2, which
 * reports the handheld's L/R as L1/R1 and a PS TV controller's L2/R2/L3/R3 apart, so all of
 * them can be bound in the game's controls. */
static const struct { unsigned mask; int gp; } buttons[] = {
	{ SCE_CTRL_CROSS, 32769 },     /* gp_face1 */
	{ SCE_CTRL_CIRCLE, 32770 },    /* gp_face2 */
	{ SCE_CTRL_SQUARE, 32771 },    /* gp_face3 */
	{ SCE_CTRL_TRIANGLE, 32772 },  /* gp_face4 */
	{ SCE_CTRL_L1, 32773 },        /* gp_shoulderl */
	{ SCE_CTRL_R1, 32774 },        /* gp_shoulderr */
	{ SCE_CTRL_L2, 32775 },        /* gp_shoulderlb (PS TV controllers) */
	{ SCE_CTRL_R2, 32776 },        /* gp_shoulderrb */
	{ SCE_CTRL_L3, 32779 },        /* gp_stickl */
	{ SCE_CTRL_R3, 32780 },        /* gp_stickr */
	{ SCE_CTRL_SELECT, 32777 },    /* gp_select */
	{ SCE_CTRL_START, 32778 },     /* gp_start */
	{ SCE_CTRL_UP, 32781 },        /* gp_padu */
	{ SCE_CTRL_DOWN, 32782 },
	{ SCE_CTRL_LEFT, 32783 },
	{ SCE_CTRL_RIGHT, 32784 },
};

static double stick(unsigned char v)
{
	double d = ((int)v - 128) / 127.0;
	if (d < -1) d = -1;
	if (d > 1) d = 1;
	return d;
}

/* Gamepad slots 0 and 1 (the game has two players at most: Swap Mode). The handheld's
 * controls are port 0. On a PS TV, port 1 is the first controller (port 0 mirrors it) and port
 * 2 the second, which is slot 1 while it is paired (checked about twice a second). */
static void poll_pad(int slot, int port, unsigned *prev, bool *first)
{
	SceCtrlData pad;
	memset(&pad, 0, sizeof(pad));
	if (sceCtrlPeekBufferPositiveExt2(port, &pad, 1) < 0 && slot == 0 && port != 0)
		sceCtrlPeekBufferPositiveExt2(0, &pad, 1);
	unsigned changed = pad.buttons ^ *prev;
	for (size_t i = 0; i < sizeof buttons / sizeof buttons[0]; i++)
		if ((changed & buttons[i].mask) || *first)
			input_pad_button(slot, buttons[i].gp, (pad.buttons & buttons[i].mask) != 0);
	*prev = pad.buttons;
	*first = false;
	input_pad_axis(slot, 32785, stick(pad.lx));   /* gp_axislh */
	input_pad_axis(slot, 32786, stick(pad.ly));
	input_pad_axis(slot, 32787, stick(pad.rx));
	input_pad_axis(slot, 32788, stick(pad.ry));
}

/* A keyboard: Bluetooth (paired in the Vita's settings), or USB on a PS TV. The game takes it as
 * it does on PC: the first key pressed makes it player 1's, a button gives it back. One may be
 * connected at any time, so it is looked for about twice a second.
 * (sceHidKeyboardRead fills a plain array of reports, oldest first, whatever the header's type
 * says; SDL2's Vita keyboard does the same. Vita3K has only stubs that answer 0.) */
static void poll_keyboard(int frame)
{
	static HidKeys keys;
	static int handle;
	if (frame % 30 == 0) {
		int found = 0;
		int n = sceHidKeyboardEnumerate(&found, 1);
		if (n >= 0 && found > 0 && found != handle) {
			fprintf(stderr, "[input] keyboard connected (handle 0x%08x, %d found)\n", (unsigned)found, n);
			hid_release_all(&keys);
			handle = found;
		}
	}
	if (handle <= 0)
		return;
	static SceHidKeyboardReport rep[SCE_HID_MAX_REPORT];
	int n = sceHidKeyboardRead(handle, (SceHidKeyboardReport **)&rep, SCE_HID_MAX_REPORT);
	if (n < 0) {
		fprintf(stderr, "[input] keyboard gone (0x%08x)\n", (unsigned)n);
		hid_release_all(&keys);
		handle = 0;
		return;
	}
	static bool logged;   /* the first report, to see on the console that the layout is right */
	if (n > 0 && !logged) {
		logged = true;
		const uint8_t *b = (const uint8_t *)&rep[0];
		fprintf(stderr, "[input] keyboard: %d report%s, the first %02x %02x %02x  %02x %02x %02x %02x %02x %02x\n", n,
		        n > 1 ? "s" : "", b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7], b[8]);
	}
	for (int i = 0; i < n && i < SCE_HID_MAX_REPORT; i++)
		hid_report(&keys, rep[i].modifiers[0], rep[i].keycodes);
}

/* Rumble, for the controllers of a PS TV (the handheld has no motors). The game sets the
 * strength of both motors every frame. It is passed on when it changes, and again twice a
 * second while a motor runs. When the game stops setting it (it is not running), the motors stop. */
static struct { SceCtrlActuator want, sent; int port, age, resend; } rumble[2];

static void rumble_set(int slot, double l, double r)
{
	if (slot < 0 || slot > 1)
		return;
	double v[2] = { l, r };
	for (int i = 0; i < 2; i++)
		v[i] = v[i] > 0 ? v[i] < 1 ? v[i] : 1 : 0;
	rumble[slot].want.large = (unsigned char)(v[0] * 255);   /* left: the strong motor */
	rumble[slot].want.small = (unsigned char)(v[1] * 255);
	rumble[slot].age = 0;
}

static void rumble_update(int slot, int port)   /* port 0 = no controller with motors */
{
	if (rumble[slot].port != port) {
		rumble[slot].port = port;
		memset(&rumble[slot].sent, 0, sizeof rumble[slot].sent);
	}
	if (!port)
		return;
	if (++rumble[slot].age > 15)
		memset(&rumble[slot].want, 0, sizeof rumble[slot].want);
	SceCtrlActuator *w = &rumble[slot].want, *s = &rumble[slot].sent;
	bool on = w->small || w->large;
	if (w->small == s->small && w->large == s->large && !(on && ++rumble[slot].resend >= 30))
		return;
	rumble[slot].resend = 0;
	int r = sceCtrlSetActuator(port, w);
	*s = *w;
	static bool logged;   /* once, to see on the console that it is accepted */
	if (!logged) {
		logged = true;
		fprintf(stderr, "[input] rumble on port %d: %d, %d (0x%08x)\n", port, w->small, w->large, (unsigned)r);
	}
}

static void rumble_stop(void)
{
	for (int i = 0; i < 2; i++) {
		memset(&rumble[i].want, 0, sizeof rumble[i].want);
		rumble_update(i, rumble[i].port);
	}
}

/* the front touch screen: a new touch is a mouse click (the title screen's character) */
static void poll_touch(void)
{
	static uint32_t down[SCE_TOUCH_MAX_REPORT], ndown;
	SceTouchData t;
	memset(&t, 0, sizeof t);
	if (sceTouchPeek(SCE_TOUCH_PORT_FRONT, &t, 1) < 0)
		return;
	uint32_t n = t.reportNum < SCE_TOUCH_MAX_REPORT ? t.reportNum : SCE_TOUCH_MAX_REPORT;
	for (uint32_t i = 0; i < n; i++) {
		bool held = false;
		for (uint32_t k = 0; k < ndown; k++)
			held |= down[k] == t.report[i].id;
		if (!held)
			input_mouse_press(t.report[i].x / 1920.0, t.report[i].y / 1088.0);
	}
	for (uint32_t i = 0; i < n; i++)
		down[i] = t.report[i].id;
	ndown = n;
}

static void poll_input(void)
{
	static unsigned prev[2];
	static bool first[2] = { true, true }, second;
	static int port0, frames;
	poll_keyboard(frames);
	poll_touch();
	if (frames++ % 30 == 0) {
		SceCtrlPortInfo info;
		memset(&info, 0, sizeof info);
		if (sceCtrlGetControllerPortInfo(&info) >= 0) {
			port0 = info.port[1] != SCE_CTRL_TYPE_UNPAIRED ? 1 : 0;
			bool now = info.port[2] != SCE_CTRL_TYPE_UNPAIRED;
			if (now != second) {
				fprintf(stderr, "[input] second controller %s\n", now ? "connected" : "disconnected");
				input_pad_connect(1, now);
				second = now;
				prev[1] = 0;
				first[1] = true;
			}
		}
	}
	poll_pad(0, port0, &prev[0], &first[0]);
	if (second)
		poll_pad(1, 2, &prev[1], &first[1]);
	rumble_update(0, port0);
	rumble_update(1, second ? 2 : 0);
}

static void quad(int tex, float x, float y, float w, float h, uint32_t col)
{
	GfxVert v[6] = {
		{ x, y, 0, 0, col }, { x + w, y, 1, 0, col }, { x + w, y + h, 1, 1, col },
		{ x, y, 0, 0, col }, { x + w, y + h, 1, 1, col }, { x, y + h, 0, 1, col },
	};
	gfx_draw(tex, GFX_TRIANGLES, v, 6);
}

/* Render self-test, run when ux0:data/PizzaTower/gfxtest exists: a blue screen with a red
 * quad drawn directly (left), and a 256x256 render target cleared green with a yellow quad
 * inside, drawn to the screen (right). Loops forever. */
static void gfx_selftest(void)
{
	fprintf(stderr, "gfx self-test\n");
	log_sync();
	int rt = gfx_target_create(256, 256);
	/* 2x2 checker as RGBA and as P8 (palette 0 = magenta, 1 = cyan) */
	static const uint32_t rgba[4] = { 0xffff00ffu, 0xffffff00u, 0xffffff00u, 0xffff00ffu };
	static uint32_t pal[256] = { 0xffff00ffu, 0xffffff00u };
	static const uint8_t idx[4] = { 0, 1, 1, 0 };
	int t_rgba = gfx_tex_create(2, 2, rgba);
	int t_p8 = gfx_tex_create_p8(2, 2, pal, idx);
	fprintf(stderr, "self-test textures rgba=%d p8=%d\n", t_rgba, t_p8);
	for (int frame = 0;; frame++) {
		gfx_set_target(rt, 256, 256);
		gfx_set_projection(0, 0, 256, 256);
		gfx_clear(0x00ff00, 1);
		quad(0, 64, 64, 128, 64, 0xff00ffffu);
		gfx_set_target(0, 960, 544);
		gfx_set_projection(0, 0, 960, 544);
		gfx_clear(0xff0000, 1);
		quad(0, 100, 100, 300, 300, 0xff0000ffu);
		quad(rt, 500, 100, 300, 300, 0xffffffffu);
		quad(t_rgba, 100, 420, 100, 100, 0xffffffffu);
		quad(t_p8, 250, 420, 100, 100, 0xffffffffu);
		gfx_flush();
		vglSwapBuffers(GL_FALSE);
		gfx_end_frame();
		if (frame == 60) {
			fprintf(stderr, "self-test running\n");
			log_sync();
		}
	}
}

/* the frame's present, on the GL thread (the render thread when it is on). vitaGL's
 * free-memory queries walk its heaps, which the GL thread changes: they are asked here too
 * (bit 1 RAM, bit 2 VRAM; the VRAM walk takes 10-14 ms on the console, so only on request
 * at room changes) */
static volatile int mem_query;
static volatile size_t mem_ram_free, mem_vram_free;

static void vita_present(void)
{
	vglSwapBuffers(GL_FALSE);
	int q = mem_query;
	if (q) {
		if (q & 1)
			mem_ram_free = vglMemFree(VGL_MEM_RAM);
		if (q & 2)
			mem_vram_free = vglMemFree(VGL_MEM_VRAM);
		mem_query = 0;
	}
}

int main(void)
{
	sceIoMkdir(DATA_DIR, 0777);
	log_open();
	fprintf(stderr, "Pizza Tower Vita starting\n");
	log_sync();

	scePowerSetArmClockFrequency(444);
	scePowerSetBusClockFrequency(222);
	scePowerSetGpuClockFrequency(222);
	scePowerSetGpuXbarClockFrequency(166);

	sceSysmoduleLoadModule(SCE_SYSMODULE_APPUTIL);
	SceAppUtilInitParam init;
	SceAppUtilBootParam boot;
	memset(&init, 0, sizeof(init));
	memset(&boot, 0, sizeof(boot));
	sceAppUtilInit(&init, &boot);
	SceCommonDialogConfigParam cfg;
	sceCommonDialogConfigParamInit(&cfg);
	sceAppUtilSystemParamGetInt(SCE_SYSTEM_PARAM_ID_LANG, (int *)&cfg.language);
	sceAppUtilSystemParamGetInt(SCE_SYSTEM_PARAM_ID_ENTER_BUTTON, (int *)&cfg.enterButtonAssign);
	sceCommonDialogSetConfigParam(&cfg);

	/* GXM render targets are created for a fixed number of scenes per frame, and vitaGL
	 * defaults to 1. Pizza Tower switches surfaces mid-frame (application surface, HUD
	 * surfaces, back to the screen), so the screen gets 3 scenes a frame in levels and a
	 * HUD surface 2. Going over the limit lets a scene overwrite GPU data the previous one
	 * is still using, which crashed the GPU on entering a level. 8 is GXM's maximum. */
	vglSetupRenderTargetScenesNum(8, 8);
	/* The compiled game code (pt.code, see aot_load.c) goes into executable memory blocks
	 * taken from the same memory vitaGL claims at init (all but the reserve below), so it
	 * is loaded first. Loaded after vitaGL, it ate the reserve: only 3 of its parts fit,
	 * and a later render target creation failed and crashed the console mid-escape. */
	if (file_exists(DATA_DIR "/pt.code") && !file_exists(DATA_DIR "/nocode"))
		aot_preload(DATA_DIR "/pt.code");
	/* The reserve vitaGL leaves holds the GXM render targets (0.4-0.9 MB for each surface,
	 * and about 20 can exist). With 12 MB it ran out; vitaGL's own pool never had less than
	 * 55 MB free, so it can spare this. */
	vglInitExtended(0, 960, 544, 32 * 1024 * 1024, SCE_GXM_MULTISAMPLE_NONE);
	vglSetupRuntimeShaderCompiler(SHARK_OPT_UNSAFE, GL_TRUE, GL_TRUE, GL_TRUE);

	sceCtrlSetSamplingMode(SCE_CTRL_MODE_ANALOG_WIDE);
	sceCtrlSetSamplingModeExt(SCE_CTRL_MODE_ANALOG_WIDE);
	sceTouchSetSamplingState(SCE_TOUCH_PORT_FRONT, SCE_TOUCH_SAMPLING_STATE_START);

	snprintf(g_game_dir, sizeof(g_game_dir), "%s", DATA_DIR);
	snprintf(g_save_dir, sizeof(g_save_dir), "%s", DATA_DIR);
	if (!file_exists(DATA_DIR "/data.win"))
		fatal("data.win was not found.\n\nCopy data.win and the lang folder from your PC copy of "
		      "Pizza Tower to ux0:data/PizzaTower/.");
	if (!file_exists(DATA_DIR "/pt.pak"))
		fatal("pt.pak was not found.\n\nMake it on your PC with ptconvert from the same data.win "
		      "and copy it to ux0:data/PizzaTower/.");
	g_pack_path = DATA_DIR "/pt.pak";
	g_tex_budget = (size_t)TEX_BUDGET_MB << 20;
	{
		/* keep texture pages within video memory where possible (see g_tex_soft_budget),
		 * leaving room for the game's surfaces, which live there too. vitaGL's own buffers
		 * take part of the pool (console: 96 MB pool, 85.9 MB free here), so size it from
		 * what is free now. That figure is not always trustworthy (Vita3K reports 0.5 MB here, the
		 * console nonsense once the pool has overflowed), so fall back to a fixed size. */
		size_t total = vglMemTotal(VGL_MEM_VRAM), vfree = vglMemFree(VGL_MEM_VRAM);
		size_t reserve = (size_t)VRAM_RESERVE_MB << 20;
		bool plausible = vfree >= reserve + (16u << 20) && vfree <= total;
		g_tex_soft_budget = plausible ? vfree - reserve : (size_t)VRAM_FALLBACK_MB << 20;
		fprintf(stderr, "video memory %u KB, %u KB free%s; texture pages: %u MB soft limit, %u MB hard limit\n",
		        (unsigned)(total / 1024), (unsigned)(vfree / 1024), plausible ? "" : " (implausible, using a fixed size)",
		        (unsigned)(g_tex_soft_budget >> 20), (unsigned)TEX_BUDGET_MB);
		/* the game boots to its title screen; levelselect.txt boots into the level select
		 * instead, with its own save files (levelselect.c; tests) */
		g_lsel_enabled = false;
		FILE *ls = fopen(DATA_DIR "/levelselect.txt", "rb");
		if (ls) {
			fclose(ls);
			g_lsel_enabled = true;
			fprintf(stderr, "levelselect.txt: level select boot\n");
		}
		/* debug: nopend.txt turns off deferred fills and skipped no-op draws (gfx_gl.c) */
		FILE *np = fopen(DATA_DIR "/nopend.txt", "rb");
		if (np) {
			fclose(np);
			g_no_pend = 1;
			fprintf(stderr, "nopend.txt: deferred fills off\n");
		}
		/* debug: nopalcache.txt turns off the palette-swap cache (gfx_gl.c) */
		FILE *npc = fopen(DATA_DIR "/nopalcache.txt", "rb");
		if (npc) {
			fclose(npc);
			g_no_palcache = 1;
			fprintf(stderr, "nopalcache.txt: palette cache off\n");
		}
		/* debug: nopalswap turns off the swapped-palette draws (palswap_try, gfx_gl.c) */
		if (file_exists(DATA_DIR "/nopalswap")) {
			extern int g_no_palswap;
			g_no_palswap = 1;
			fprintf(stderr, "nopalswap: swapped palettes off\n");
		}
		/* debug: texsoft.txt = "<soft limit MB> [idle frames]" */
		FILE *f = fopen(DATA_DIR "/texsoft.txt", "rb");
		if (f) {
			int mb = 0, idle = 0;
			if (fscanf(f, "%d %d", &mb, &idle) >= 1 && mb > 0)
				g_tex_soft_budget = (size_t)mb << 20;
			if (idle > 0)
				g_tex_idle_frames = (uint32_t)idle;
			fclose(f);
			fprintf(stderr, "texsoft.txt: soft limit %u MB, idle %u frames\n",
			        (unsigned)(g_tex_soft_budget >> 20), (unsigned)g_tex_idle_frames);
		}
	}

	uint64_t t0 = sceKernelGetProcessTimeWide();
	GameData *gd = data_load(DATA_DIR "/data.win");
	if (!gd)
		fatal("data.win or pt.pak could not be read. If you updated the game, make pt.pak again "
		      "with ptconvert. Details are in ux0:data/PizzaTower/log.txt.");
	fprintf(stderr, "data loaded in %.1f s\n", (sceKernelGetProcessTimeWide() - t0) / 1e6);

	if (!gfx_init())
		fatal("The graphics could not start (is libshacccg.suprx installed?). "
		      "Details are in ux0:data/PizzaTower/log.txt.");
	g_win_w = 960;
	g_win_h = 544;
	g_fullscreen = true;
	fprintf(stderr, "graphics ready\n");
	log_sync();
	g_prof_on = file_exists(DATA_DIR "/profile");
	g_prof_duty = 3;
	if (g_prof_on) {
		/* the file may hold "FRAMES [DUTY]": report every FRAMES frames, one window in DUTY */
		FILE *f = fopen(DATA_DIR "/profile", "rb");
		int iv = 0, du = 0;
		if (f) {
			if (fscanf(f, "%d %d", &iv, &du) >= 1 && iv > 0)
				g_prof_interval = iv;
			if (du > 0)
				g_prof_duty = du;
			fclose(f);
		}
	}
	if (file_exists(DATA_DIR "/profsample")) {   /* the sampling profiler: next to no cost */
		prof_sample_start();
		g_prof_col = file_exists(DATA_DIR "/profcol");   /* + collision by caller: ~1 ms a frame */
		fprintf(stderr, "sampling profiler on (report every %d frames)\n", g_prof_interval);
	} else if (g_prof_on)
		fprintf(stderr, "profiler on (report every %d frames, one window in %d)\n", g_prof_interval, g_prof_duty);
	extern bool g_p8_expand;
	g_p8_expand = file_exists(DATA_DIR "/p8expand");
	if (g_p8_expand)
		fprintf(stderr, "debug: P8 atlases uploaded as RGBA\n");
	extern int g_gpu_time;
	g_gpu_time = file_exists(DATA_DIR "/gputime");
	if (g_gpu_time)
		fprintf(stderr, "debug: GPU timing on (waits for the GPU at each render target change; slower)\n");
	if (file_exists(DATA_DIR "/gfxtest"))
		gfx_selftest();
	/* debug: gpusync holds a room name (or nothing for every room); entering that room
	 * traces each GPU operation for 120 frames (see g_gpu_trace in gfx_gl.c) */
	{
		FILE *f = fopen(DATA_DIR "/gpusync", "rb");
		if (f) {
			size_t n = fread(gpusync_room, 1, sizeof(gpusync_room) - 1, f);
			fclose(f);
			gpusync_room[n] = 0;
			gpusync_room[strcspn(gpusync_room, " \t\r\n")] = 0;
			extern void (*g_room_hook)(const char *name);
			g_room_hook = gpusync_hook;
			fprintf(stderr, "debug: GPU trace on entering %s\n", gpusync_room[0] ? gpusync_room : "any room");
		}
	}

	/* the render thread (gfx_mt.c): every GL call on core 1. norenderthread turns it off;
	 * the GPU debug modes need GL on this thread. */
	gfx_mt_set_present(vita_present);
	{
		extern unsigned g_gfx_tex_created;
		if (file_exists(DATA_DIR "/norenderthread"))
			fprintf(stderr, "norenderthread: GL on the game thread\n");
		else if (g_gpu_time || gpusync_room[0] || file_exists(DATA_DIR "/gpusync"))
			fprintf(stderr, "render thread off (GPU debug mode)\n");
		else if (g_gfx_tex_created)
			fprintf(stderr, "render thread off (%u textures made before it)\n", g_gfx_tex_created);
		else
			gfx_mt_start(NULL, vita_present);
		/* framesahead holds 1-3: how far the game may run ahead of the screen (default 2;
		 * 1 is a frame less input delay, but any frame over 16.7 ms then misses a vsync) */
		FILE *fa = fopen(DATA_DIR "/framesahead", "rb");
		if (fa) {
			int n = 0;
			if (fscanf(fa, "%d", &n) == 1 && n >= 1 && n <= 3)
				g_frames_ahead = n;
			fclose(fa);
		}
		if (gfx_mt_active())
			fprintf(stderr, "render thread: the game runs up to %d frame%s ahead\n", g_frames_ahead, g_frames_ahead > 1 ? "s" : "");
	}

	rng_seed((uint32_t)sceKernelGetProcessTimeLow());
	VM *vm = vm_new(gd);
	/* the game's scripts compiled to native code by ptconvert on the PC (optional) */
	if (file_exists(DATA_DIR "/pt.code") && !file_exists(DATA_DIR "/nocode"))
		aot_load(gd, gd->datawin_size, DATA_DIR "/pt.code");
	extern VM *g_vm_for_log;
	g_vm_for_log = vm;
	input_pad_connect(0, true);
	input_pad_set_rumble(rumble_set);
	start_sound();
	game_start(vm);
	if (file_exists(DATA_DIR "/watchdog")) {
		SceUID th = sceKernelCreateThread("pt_watchdog", watchdog_thread, 0x10000100, 0x4000, 0, 0, NULL);
		if (th >= 0)
			sceKernelStartThread(th, 0, NULL);
	}

	uint64_t stat_t0 = sceKernelGetProcessTimeWide(), stat_work = 0, stat_swap = 0;
	int stat_frames = 0, stat_prof_frames = 0, last_room = vm->room;
	int stat_slow = 0, stat_max_frame = 0;
	uint64_t stat_max_us = 0, stat_max_work = 0, stat_pl_n = 0, stat_pl_us = 0;
	/* debug: with ux0:data/PizzaTower/bench.txt the drawing cycles through g_bench_mode
	 * 0-6 (gfx_gl.c), three [perf] windows each, to see what limits the frame rate */
	bool bench = file_exists(DATA_DIR "/bench.txt");
	int bench_windows = 0;
	if (bench)
		fprintf(stderr, "[bench] mode 0 (normal)\n");

	/* test actions (same syntax as the PC switches, e.g. "--goto entrance_7@100"), read
	 * from ux0:data/PizzaTower/testact.txt when present */
	static TestAct acts[TESTACT_MAX];   /* static: 256 of them are too big for a thread stack */
	int nacts = 0;
	{
		FILE *f = fopen(DATA_DIR "/testact.txt", "rb");
		if (f) {
			static char text[4096];
			size_t n = fread(text, 1, sizeof(text) - 1, f);
			fclose(f);
			text[n] = 0;
			char *argv[64];
			int argc = 0;
			for (char *t = strtok(text, " \t\r\n"); t && argc < 64; t = strtok(NULL, " \t\r\n"))
				argv[argc++] = t;
			for (int i = 0; i < argc; i++)
				if (!testact_parse(argc, argv, &i, acts, &nacts))
					fprintf(stderr, "testact.txt: unknown switch %s\n", argv[i]);
			fprintf(stderr, "testact.txt: %d actions\n", nacts);
		}
	}
	/* debug: drawlog holds a frame number; that frame's draws are logged */
	int drawlog_frame = -1;
	{
		FILE *df = fopen(DATA_DIR "/drawlog", "r");
		if (df) {
			if (fscanf(df, "%d", &drawlog_frame) != 1)
				drawlog_frame = 900;
			fclose(df);
			fprintf(stderr, "debug: logging the draws of frame %d\n", drawlog_frame);
		}
	}
	int frame_no = 0;
	mem_query = 3;   /* both free-memory figures at the first present (the GL thread asks them) */
	while (!vm->game_end) {
		poll_input();
		{
			extern int g_draw_log;
			g_draw_log = frame_no == drawlog_frame ? 100000 : 0;
		}
		testact_frame(vm, frame_no++, acts, nacts);
		extern uint64_t g_page_load_us, g_page_load_n, g_page_load_px;
		extern unsigned g_gfx_tex_created, g_gfx_targets_reused;
		uint64_t w0 = sceKernelGetProcessTimeWide();
		uint64_t pl_us0 = g_page_load_us, pl_n0 = g_page_load_n, pl_px0 = g_page_load_px;
		extern uint64_t g_io_us;
		extern unsigned g_io_n;
		uint64_t io_us0 = g_io_us;
		unsigned io_n0 = g_io_n;
		GfxStats gs0 = g_gfx_stats;
		g_diag_where = "game_frame";
		game_frame(vm);
		uint64_t w_us = sceKernelGetProcessTimeWide() - w0;
		stat_work += w_us;
		input_end_frame();
		g_diag_where = "vglSwapBuffers";
		if (g_prof_on)
			prof_swap_begin();
		if (g_gpu_trace) {
			fprintf(stderr, "[gpu] swap\n");
			log_sync();
		}
		uint64_t s0 = sceKernelGetProcessTimeWide();
		if (g_frame_drawn)
			gfx_present();   /* the swap and gfx_end_frame; with the render thread, the wait for the last frame */
		uint64_t s_us = sceKernelGetProcessTimeWide() - s0;
		stat_swap += s_us;
		if (g_gpu_time) {
			extern void gfx_gpu_time_wait(int target), gfx_gpu_time_frame_end(int frame);
			gfx_gpu_time_wait(0);   /* the screen's last scene */
			gfx_gpu_time_frame_end(frame_no);
		}
		/* one slow frame (over 3 frames' time) gets its own line: what the CPU and the GPU
		 * were doing, and texture pages loaded that frame */
		/* per window: frames that missed a vsync and the slowest one (the [perf] line) */
		if (w_us + s_us > 20000)
			stat_slow++;
		if (w_us + s_us > stat_max_us)
			stat_max_us = w_us + s_us, stat_max_work = w_us, stat_max_frame = frame_no;
		if (w_us + s_us > 50000) {
			fprintf(stderr, "[spike] frame %d in %s: work %.1f ms (page loads %u, %.1f ms, %.2f Mpx; file access %u, "
			        "%.1f ms), swap %.1f ms, %u draws, %.2f Mpx, %u target switches, %u textures created and %u targets reused so far\n",
			        frame_no, gd->rooms[vm->room].name, w_us / 1000.0, (unsigned)(g_page_load_n - pl_n0),
			        (g_page_load_us - pl_us0) / 1000.0, (g_page_load_px - pl_px0) / 1e6, g_io_n - io_n0,
			        (g_io_us - io_us0) / 1000.0, s_us / 1000.0,
			        g_gfx_stats.draws - gs0.draws, (g_gfx_stats.pixels - gs0.pixels) / 1e6,
			        g_gfx_stats.targets - gs0.targets, g_gfx_tex_created, g_gfx_targets_reused);
		}
		if (g_gpu_trace) {
			glFinish();
			fprintf(stderr, "[gpu] swap done\n");
			log_sync();
		}
		if (g_prof_on)
			prof_swap_end();
		g_diag_where = NULL;
		prof_frame_end();

		if (vm->room != last_room) {
			fprintf(stderr, "room -> %s\n", gd->rooms[vm->room].name);
			last_room = vm->room;
			mem_query |= 2;   /* VRAM free: at the present of a frame that loads anyway */
			log_sync();
		}
		stat_frames++;
		stat_prof_frames += g_prof_on;
		g_frames_done++;
		uint64_t now = sceKernelGetProcessTimeWide();
		if (now - stat_t0 >= 2000000) {
			PROF_SZONE_BEGIN(PZ_PERFLOG);
			/* vitaGL's VRAM free figure is nonsense once that pool has overflowed (it read
			 * ~1.9 GB on the console); show it only while it is plausible */
			uint64_t pb0 = sceKernelGetProcessTimeWide();
			/* vglMemFree(VRAM) walks vitaGL's heap: 10-14 ms on the console in a level, every
			 * 2 s. The figure shown is from the last room change (those frames load anyway);
			 * both figures are asked for at a present (vita_present). */
			size_t vfree = mem_vram_free;
			uint64_t pb_vram = sceKernelGetProcessTimeWide() - pb0;
			char vbuf[24];
			if (vfree <= vglMemTotal(VGL_MEM_VRAM))
				snprintf(vbuf, sizeof(vbuf), "%u KB", (unsigned)(vfree / 1024));
			else
				snprintf(vbuf, sizeof(vbuf), "n/a");
			extern unsigned g_tex_evictions;
			uint64_t pb1 = sceKernelGetProcessTimeWide();
			size_t rfree = mem_ram_free;
			mem_query |= 1;
			uint64_t pb_ram = sceKernelGetProcessTimeWide() - pb1;
			/* the C heap (200 MB, malloc): in use, free inside what it has taken, never taken;
			 * long sessions ran it short (texture reads failing, then a crash) */
			struct mallinfo hmi = mallinfo();
			/* what is left for GXM render targets (see the reserve in main) */
			SceKernelFreeMemorySizeInfo smi;
			smi.size = sizeof smi;
			int sys_kb = sceKernelGetFreeMemorySize(&smi) < 0 ? -1 : (int)(smi.size_user / 1024);
			fprintf(stderr, "[perf] %.1f fps, %.2f ms work/frame, %d textures (%.1f MB, %u dropped so far), free VRAM at room start %s, RAM %u KB, heap %u KB in use + %u KB free + %u KB untouched, system %d KB%s\n",
			        stat_frames * 1e6 / (now - stat_t0), stat_work / 1000.0 / stat_frames, draw_pages_loaded(),
			        draw_page_bytes() / 1048576.0, g_tex_evictions, vbuf,
			        (unsigned)(rfree / 1024), (unsigned)(hmi.uordblks / 1024), (unsigned)(hmi.fordblks / 1024),
			        (unsigned)((_newlib_heap_size_user - (int)hmi.arena) / 1024), sys_kb,
			        stat_prof_frames == 0 ? "" : stat_prof_frames == stat_frames ? ", profiler on" : ", profiler partly on");
			uint64_t pb2 = sceKernelGetProcessTimeWide();
			audio_log_stats();
			uint64_t pb_snd = sceKernelGetProcessTimeWide() - pb2;
			/* per frame: time waiting in the swap (the GPU or the display), and what was drawn */
			double nf = stat_frames;
			fprintf(stderr, "[perf] per frame: swap %.2f ms, %.0f draws, %.0f verts, %.2f Mpx, %.1f target switches, "
			        "%.1f clears, %.1f shader sets; fills deferred %.1f, dropped %.1f, no-op draws skipped %.1f; "
			        "palette cache %.1f hits, %.2f misses; swapped-palette draws %.1f (%u made)\n",
			        stat_swap / 1000.0 / nf, g_gfx_stats.draws / nf,
			        g_gfx_stats.verts / nf, g_gfx_stats.pixels / 1e6 / nf, g_gfx_stats.targets / nf,
			        g_gfx_stats.clears / nf, g_gfx_stats.shader_sets / nf, g_gfx_stats.fills_deferred / nf,
			        g_gfx_stats.fills_dropped / nf, g_gfx_stats.noops_skipped / nf, g_gfx_stats.pal_hits / nf,
			        g_gfx_stats.pal_misses / nf, g_gfx_stats.swap_draws / nf, g_gfx_stats.swap_made);
			if (gfx_mt_active()) {
				double rb, rp, ri;
				unsigned rf;
				gfx_mt_stats(&rb, &rp, &ri, &rf);
				if (rf)
					fprintf(stderr, "[perf] render thread per frame: busy %.2f ms, present %.2f ms, idle %.2f ms\n",
					        rb / rf, rp / rf, ri / rf);
			}
			extern uint64_t g_page_load_us, g_page_load_n, g_page_read_us;
			static uint64_t stat_rd_us;
			extern unsigned g_pf_hits, g_pf_waits, g_pf_dropped;
			extern uint64_t g_pf_wait_us;
			static unsigned stat_pf_hits, stat_pf_waits, stat_pf_dropped;
			static uint64_t stat_pf_wait_us;
			fprintf(stderr, "[perf] frames over 20 ms: %d; slowest: frame %d, %.1f ms (work %.1f, swap %.1f); "
			        "texture page loads %u (%.1f ms, of which reading %.1f; %u read ahead, %u waits %.1f ms, "
			        "%u over the cap)\n",
			        stat_slow, stat_max_frame, stat_max_us / 1000.0, stat_max_work / 1000.0,
			        (stat_max_us - stat_max_work) / 1000.0, (unsigned)(g_page_load_n - stat_pl_n),
			        (g_page_load_us - stat_pl_us) / 1000.0, (g_page_read_us - stat_rd_us) / 1000.0,
			        g_pf_hits - stat_pf_hits, g_pf_waits - stat_pf_waits, (g_pf_wait_us - stat_pf_wait_us) / 1000.0,
			        g_pf_dropped - stat_pf_dropped);
			stat_pf_hits = g_pf_hits;
			stat_pf_waits = g_pf_waits;
			stat_pf_wait_us = g_pf_wait_us;
			stat_pf_dropped = g_pf_dropped;
			stat_slow = 0;
			stat_max_us = stat_max_work = 0;
			stat_pl_n = g_page_load_n;
			stat_pl_us = g_page_load_us;
			stat_rd_us = g_page_read_us;
			if (g_gpu_time) {
				extern void gfx_gpu_time_report(void);
				gfx_gpu_time_report();
			}
			memset(&g_gfx_stats, 0, sizeof g_gfx_stats);
			stat_t0 = now;
			stat_work = 0;
			stat_swap = 0;
			stat_frames = 0;
			stat_prof_frames = 0;
			if (bench && ++bench_windows % 3 == 0) {
				static const char *names[9] = { "normal", "no clears", "no screen clear or Pre Draw",
				                                "white texture", "base shader with discard (old)",
				                                "nothing drawn", "only clears", "screen passes without shader",
				                                "no game shaders" };
				g_bench_mode = (g_bench_mode + 1) % 9;
				fprintf(stderr, "[bench] mode %d (%s)\n", g_bench_mode, names[g_bench_mode]);
			}
			fprintf(stderr, "[perf] this block: %.2f ms (VRAM free %.2f, RAM free %.2f, sound stats %.2f)\n",
			        (sceKernelGetProcessTimeWide() - pb0) / 1000.0, pb_vram / 1000.0, pb_ram / 1000.0, pb_snd / 1000.0);
			log_sync();
			PROF_SZONE_END(PZ_PERFLOG);
		}
	}
	rumble_stop();
	log_drain();
	sceKernelExitProcess(0);
	return 0;
}
