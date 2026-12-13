/* Pizza Tower Vita Builder: makes the Vita port's data folder from the player's own Steam copy.
 *
 * Asks for the game's folder, makes pt.code (code.c: the game's scripts, compiled for the Vita),
 * pt.pak (the textures, runtime/src/pack.c) and pt.snd (the sounds, sound.c), then asks where to
 * save them. No game files and no compiled game scripts come with the program.
 *
 * usage: PizzaTowerBuilder [game folder [folder to save to]]
 *        with both it asks nothing; dropping the game's folder on the program gives it the first
 */
#include "code.h"
#include "plat.h"
#include "sha256.h"
#include "sound.h"
#include "translate.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PATH_LEN 4096
#define OUT_DIR "PizzaTower"
#define VPK "PizzaTower.vpk"   /* the app itself: next to the program, saved next to the data folder */

static char here[PATH_LEN];    /* the program's folder */
static bool automatic;         /* both folders were given: no questions */

static void say(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	vprintf(fmt, ap);
	va_end(ap);
	fflush(stdout);
}

static bool stopping;          /* the program is ending. With the two below: under plat_lock */
static bool others_at_work;    /* other_job runs */
static bool saving;

static bool is(const bool *flag)
{
	plat_lock();
	bool b = *flag;
	plat_unlock();
	return b;
}
static void set(bool *flag, bool b)
{
	plat_lock();
	*flag = b;
	plat_unlock();
}

/* stops everything and deletes the temporary files (and a file that is only half saved); also
 * when the window is closed, while the rest of the program is at work */
static void closing(void)
{
	set(&stopping, true);
	code_stop();
	for (int i = 0; i < 40 && (is(&others_at_work) || is(&saving)); i++)
		plat_sleep(50);
	plat_work_leave();
}
static _Noreturn void leave(int code)
{
	closing();
	exit(code);
}
/* waits for Enter (without a console: ends the program) */
static void wait_enter(void)
{
	char line[256];
	if (automatic || !plat_read_line(line, sizeof line))
		leave(1);
}
static _Noreturn void give_up(const char *text)
{
	say("\nError: %s\n\nPress Enter to close.\n", text);
	wait_enter();
	leave(1);
}

/* dir/name; what does not fit is cut off and then not found */
static char *join(char *out, const char *dir, const char *name)
{
	size_t n = strlen(dir);
	bool sep = n && (dir[n - 1] == '/' || dir[n - 1] == '\\');
#ifdef _WIN32
	const char *slash = "\\";
#else
	const char *slash = "/";
#endif
	if (snprintf(out, PATH_LEN, "%s%s%s", dir, sep ? "" : slash, name) >= PATH_LEN)
		out[0] = 0;
#ifdef _WIN32
	for (char *s = out; *s; s++)
		if (*s == '/')
			*s = '\\';
#endif
	return out;
}
static bool has(const char *dir, const char *name)
{
	char p[PATH_LEN];
	return plat_exists(join(p, dir, name));
}
/* is the last part of the path name? (in any case) */
static bool ends_in(const char *path, const char *name)
{
	size_t n = strlen(path), k = strlen(name);
	while (n && (path[n - 1] == '/' || path[n - 1] == '\\'))
		n--;
	if (n < k || (n > k && path[n - k - 1] != '/' && path[n - k - 1] != '\\'))
		return false;
	for (size_t i = 0; i < k; i++) {
		char a = path[n - k + i], b = name[i];
		if ((a >= 'A' && a <= 'Z' ? a + 32 : a) != (b >= 'A' && b <= 'Z' ? b + 32 : b))
			return false;
	}
	return true;
}

/* ------------------------------------------------------------------------------ the game */

/* what will be saved: from memory, or copied from a file */
typedef struct { char *name, *from; const char *p; double size; } File;
static File *files;
static int nfiles;

static char *copy_text(const char *s)
{
	char *p = malloc(strlen(s) + 1);
	return strcpy(p, s);
}
static void add_file(const char *name, const char *from, const char *p, double size)
{
	files = realloc(files, (size_t)(nfiles + 1) * sizeof *files);
	files[nfiles++] = (File){ copy_text(name), from ? copy_text(from) : NULL, p, from ? plat_size(from) : size };
}

typedef struct { const char *dir, *name; bool english; } LangDir;
static void add_lang(void *user, const char *name, bool is_dir)
{
	LangDir *d = user;
	char from[PATH_LEN], to[PATH_LEN];
	snprintf(to, sizeof to, "%s/%s", d->name, name);
	join(from, d->dir, name);
	if (is_dir) {
		LangDir sub = { from, to, false };
		plat_list(from, add_lang, &sub);
		return;
	}
	if (strcmp(to, "lang/english.txt") == 0)
		d->english = true;
	add_file(to, from, NULL, 0);
}

static Blob win, bank[3];

#define VERIFY " Let Steam verify the game's files, then try again."

/* loads the game in dir; NULL, or what is wrong with it */
static const char *open_game(const char *dir)
{
	static const char *const banks[3] = { "sound/Desktop/Master.bank", "sound/Desktop/sfx.bank", "sound/Desktop/music.bank" };
	static const char wrong[] = "This is not the version of Pizza Tower that the port was made for. It only works with the "
	                            "Steam version " GAME_VERSION ", without mods. If the game is modded or damaged, let Steam "
	                            "verify the game's files, then try again.";
	char p[PATH_LEN], sub[PATH_LEN], sha[65];
	nfiles = 0;
	if (!has(dir, "data.win") && has(dir, "Pizza Tower/data.win"))
		dir = join(sub, dir, "Pizza Tower");   /* Steam's folder with all the games */
	if (!has(dir, "data.win"))
		return "There is no data.win in that folder. Choose the folder that has PizzaTower.exe in it.";
	if (plat_size(join(p, dir, "data.win")) != (double)code_win_size)
		return wrong;
	free(win.p);
	win.p = plat_read(p, &win.n);
	if (!win.p)
		return "The game's data.win could not be read.";
	sha256_hex(win.p, win.n, sha);
	if (win.n != code_win_size || strcmp(sha, code_win_sha) != 0)
		return wrong;
	for (int i = 0; i < 3; i++) {
		free(bank[i].p);
		bank[i].p = plat_read(join(p, dir, banks[i]), &bank[i].n);
		if (!bank[i].p)
			return "The game's sound files (sound/Desktop) are missing." VERIFY;
	}
	LangDir lang = { join(p, dir, "lang"), "lang", false };
	add_file("data.win", NULL, win.p, (double)win.n);
	plat_list(p, add_lang, &lang);
	return lang.english ? NULL : "The game's lang folder is missing." VERIFY;
}

/* Pizza Tower in one of Steam's libraries */
static bool steam_game(char *out)
{
	char steam[PATH_LEN], p[PATH_LEN], lib[PATH_LEN];
	for (int i = 0; plat_steam_dir(i, steam, sizeof steam); i++) {
		if (has(join(out, steam, "steamapps/common/Pizza Tower"), "data.win"))
			return true;
		char *list = plat_read(join(p, steam, "steamapps/libraryfolders.vdf"), NULL);
		/* lines of the form  "path"  "D:\\Games"  */
		for (char *s = list; s && (s = strstr(s, "\"path\"")) != NULL;) {
			s = strchr(s + 6, '"');
			size_t n = 0;
			while (s && *++s && *s != '"' && n < sizeof lib - 1) {
				if (*s == '\\' && s[1])
					s++;
				lib[n++] = *s;
			}
			lib[n] = 0;
			if (n && has(join(out, lib, "steamapps/common/Pizza Tower"), "data.win")) {
				free(list);
				return true;
			}
		}
		free(list);
	}
	out[0] = 0;
	return false;
}

/* ------------------------------------------------------------------------------ choosing folders */

/* the folder in a typed or pasted line: without the quotes or backslashes that terminals put
 * into the path of a folder dropped on them */
static void clean_path(char *p)
{
	size_t n = strcspn(p, "\r\n");
	while (n && (p[n - 1] == ' ' || p[n - 1] == '"' || p[n - 1] == '\''))
		n--;
	p[n] = 0;
	n = strspn(p, " \"'");
	memmove(p, p + n, strlen(p + n) + 1);
#ifndef _WIN32
	if (!plat_is_dir(p)) {
		char *to = p;
		for (char *s = p; *s; s++) {
			if (*s == '\\' && s[1])
				s++;
			*to++ = *s;
		}
		*to = 0;
	}
#endif
}

/* asks for a folder until there is one */
static void choose(const char *title, char *out)
{
	for (;;) {
		int r = plat_pick_folder(title, out, PATH_LEN);
		if (r > 0)
			return;
		say(r == 0 ? "No folder was chosen. Press Enter to choose one, or type its path here and press Enter.\n"
		           : "Type or paste the path of the folder, then press Enter:\n");
		if (!plat_read_line(out, PATH_LEN))
			leave(1);
		clean_path(out);
		if (plat_is_dir(out))
			return;
		if (out[0])
			say("There is no such folder.\n");
	}
}

static void choose_game(const char *given)
{
	char dir[PATH_LEN] = "", line[256];
	if (given) {
		snprintf(dir, sizeof dir, "%s", given);
	} else if (steam_game(dir)) {
		say("Found Pizza Tower here:\n%s\n\nPress Enter to use it, or type N and press Enter to choose another folder.\n", dir);
		if (!plat_read_line(line, sizeof line))
			leave(1);
		if (line[0] == 'n' || line[0] == 'N')
			dir[0] = 0;
	}
	for (;;) {
		if (!dir[0]) {
			say("Choose your Pizza Tower folder.\n"
#ifdef __APPLE__
			    "Steam does not install Pizza Tower on a Mac, so copy the folder from a Windows PC. "
#else
			    "In Steam: right-click Pizza Tower, then Manage, then Browse local files. "
#endif
			    "The folder has PizzaTower.exe in it.\n");
			choose("Choose your Pizza Tower folder", dir);
		}
		const char *bad = open_game(dir);
		if (!bad)
			return;
		if (automatic)
			give_up(bad);
		say("\nError: %s\n\nPress Enter to choose a folder.\n", bad);
		wait_enter();
		dir[0] = 0;
	}
}

/* ------------------------------------------------------------------------------ making the files */

static char code_err[2048], other_err[512];
static Blob code;
static double tex_done;        /* with the two below: under plat_lock */
static bool code_over;

static bool tex_progress(int done, int total)
{
	plat_lock();
	tex_done = (double)done / total;
	bool go = !stopping;
	plat_unlock();
	return go;
}
static void code_job(void *arg)
{
	(void)arg;
	code_make(&code, code_err, sizeof code_err);
	set(&code_over, true);
}
/* sounds and textures; its messages go into other_err */
static void other_job(void *arg)
{
	const uint8_t *b[3];
	size_t n[3];
	for (int i = 0; i < 3; i++) {
		b[i] = (const uint8_t *)bank[i].p;
		n[i] = bank[i].n;
	}
	if (sound_make(b, n, arg, "pt.snd", other_err, sizeof other_err) && !textures_make("pt.pak", tex_progress))
		snprintf(other_err, sizeof other_err, "The textures could not be written. Is the disk full?");
	set(&others_at_work, false);
}

static void make_files(const char *sound_info)
{
	char work[PATH_LEN], cache[PATH_LEN], p[PATH_LEN];
	if (!plat_work_dir(work, sizeof work))
		give_up("No temporary folder could be made.");
	if (plat_disk_free(".") < 1.5e9)
		give_up("There is less than 1.5 GB free on the disk with the temporary files. Free some space, then try again.");
	join(cache, work, "cache");
	plat_setenv("ZIG_GLOBAL_CACHE_DIR", cache);
	plat_setenv("ZIG_LOCAL_CACHE_DIR", cache);
	FILE *f = fopen("data.win", "wb");
	bool ok = f && fwrite(win.p, 1, win.n, f) == win.n;
	if (f && fclose(f) != 0)
		ok = false;
	if (!ok || !game_load("data.win"))
		give_up("A temporary file could not be written. Is the disk full?");
	remove("data.win");

	say("\nMaking your files. This takes a few minutes. Keep this window open.\n");
	double t0 = plat_seconds();
	plat_busy(true);
	others_at_work = true;
	PlatThread *a = plat_thread(code_job, NULL), *b = plat_thread(other_job, (void *)sound_info);
	bool failed = false;
	for (bool over = false; !over;) {
		plat_sleep(250);
		double done = code_progress() * 90;
		plat_lock();
		done += tex_done * 10;
		failed = (code_over && !code.p) || (!others_at_work && other_err[0]);
		over = failed || (code_over && !others_at_work);
		plat_unlock();
		if (is(&stopping))
			plat_sleep(60000);   /* closing() ends the program */
		say("\r%.0f%% done ", done);
	}
	plat_busy(false);
	if (failed) {
		code_stop();
		give_up(other_err[0] ? other_err : code_err);
	}
	plat_join(a);
	plat_join(b);
	double t = plat_seconds() - t0;
	say("\r100%% done\n\nYour files are ready. It took ");
	say(t < 90 ? "%.0f seconds.\n" : "%.0f minutes.\n", t < 90 ? t : t / 60);
	for (int i = 0; i < 3; i++)
		free(bank[i].p);
	add_file("pt.pak", join(p, work, "pt.pak"), NULL, 0);
	add_file("pt.snd", join(p, work, "pt.snd"), NULL, 0);
	add_file("pt.code", NULL, code.p, (double)code.n);
	add_file(VPK, join(p, here, VPK), NULL, 0);
}

/* ------------------------------------------------------------------------------ saving */

static double saved, total;

static bool save_file(const File *f, const char *to)
{
	enum { STEP = 1 << 20 };
	static char buf[STEP];
	FILE *in = f->from ? plat_fopen(f->from, "rb") : NULL, *out = plat_fopen(to, "wb");
	bool ok = out && (in || !f->from);
	for (double at = 0; ok && at < f->size;) {
		size_t n = f->size - at < STEP ? (size_t)(f->size - at) : STEP;
		const char *p = f->from ? buf : f->p + (size_t)at;
		ok = !is(&stopping) && (!in || fread(buf, 1, n, in) == n) && fwrite(p, 1, n, out) == n;
		at += (double)n;
		saved += (double)n;
		say("\r%.0f%% done ", total > 0 ? 100 * saved / total : 100);
	}
	ok = ok && plat_flush(out);
	if (in)
		fclose(in);
	if (out && fclose(out) != 0)
		ok = false;
	if (!ok && out)
		plat_delete(to);   /* half a file is worse than none */
	return ok;
}

/* Saves into the folder dir. On the memory card the files go to data/PizzaTower. Only the listed
 * files are written: saves and settings already there stay. */
static bool save(const char *dir)
{
	char data[PATH_LEN], out[PATH_LEN], p[PATH_LEN];
	bool card = false;
	if (has(dir, "PizzaTower.exe")) {
		say("\nThat is the folder of the game itself. Choose another one.\n");
		return false;
	}
	if (ends_in(dir, OUT_DIR)) {
		snprintf(out, sizeof out, "%s", dir);
	} else if (ends_in(dir, "data")) {
		join(out, dir, OUT_DIR);
	} else {
		/* folders only the root of a Vita's memory card has */
		card = has(dir, "appmeta") || has(dir, "tai") || has(dir, "data/" OUT_DIR) || has(dir, "VitaShell");
		if (card && !plat_mkdir(join(data, dir, "data"))) {
			say("\nThat folder cannot be written to.\n");
			return false;
		}
		join(out, card ? data : dir, OUT_DIR);
	}
	double room = plat_disk_free(dir);
	total = saved = 0;
	for (int i = 0; i < nfiles; i++) {
		double old = plat_size(strcmp(files[i].name, VPK) == 0 ? join(p, dir, VPK) : join(p, out, files[i].name));
		total += files[i].size;
		room += old > 0 ? old : 0;
	}
	if (room < total + 1e6) {
		say("\nThere is not enough space: %.0f MB are needed, %.0f MB are free.\n", total / 1e6, room / 1e6);
		return false;
	}
	say("\nSaving to %s\n", out);
	if (!plat_mkdir(out)) {
		say("That folder cannot be written to.\n");
		return false;
	}
	for (int i = 0; i < nfiles; i++) {
		const File *f = &files[i];
		join(p, strcmp(f->name, VPK) == 0 ? dir : out, f->name);
		/* the folders inside lang */
		for (char *s = p + strlen(p) - strlen(f->name); (s = strpbrk(s, "/\\")) != NULL; s++) {
			char slash = *s;
			*s = 0;
			plat_mkdir(p);
			*s = slash;
		}
		set(&saving, true);
		bool ok = !is(&stopping) && save_file(f, p);
		set(&saving, false);
		if (is(&stopping))
			plat_sleep(60000);
		if (!ok) {
			say("\nSaving stopped at %s. Is the folder still there, and is there enough space?\n", f->name);
			return false;
		}
	}
	say("\r100%% done\n\n");
	if (card)
		say("Everything is on the memory card. Eject it before you take it out.\n"
		    "On the Vita, install ux0:" VPK " with VitaShell. Saves that were already there are kept.\n");
	else
		say("Copy the " OUT_DIR " folder to ux0:data on the Vita, so that it has ux0:data/" OUT_DIR "/data.win.\n"
		    "Then install " VPK " with VitaShell. It is in the folder you chose.\n");
	return true;
}

/* ------------------------------------------------------------------------------ */

int main(int argc, char **argv)
{
	char dir[PATH_LEN], p[PATH_LEN], err[512];
	plat_start(&argc, &argv, closing);
	automatic = argc > 2;
	say("Pizza Tower Vita Builder\n\n"
	    "Turns a Steam copy of Pizza Tower into the files the Vita port uses.\n"
	    "Nothing is uploaded as your computer will do all of the work.\n\n");
	if (!plat_program_dir(here, sizeof here))
		give_up("The builder could not find its own folder.");
	char *sound_info = plat_read(join(p, here, "files/sound.txt"), NULL);
	bool ok = code_setup(join(dir, here, "files"), err, sizeof err);
	if (ok && (!sound_info || !has(here, VPK))) {
		snprintf(err, sizeof err, "The file %s is missing.", sound_info ? VPK : "files/sound.txt");
		ok = false;
	}
	if (!ok) {
		snprintf(p, sizeof p, "%s Unpack the whole builder folder, then start it from there.", err);
		give_up(p);
	}
	choose_game(argc > 1 ? argv[1] : NULL);
	make_files(sound_info);
	if (automatic)
		leave(save(argv[2]) ? 0 : 1);
	say("Choose where to save them: the Vita's memory card, or any other folder.\n");
	for (;;) {
		choose("Choose the memory card or another folder to save to", dir);
		if (save(dir))
			break;
		say("Press Enter to choose another folder.\n");
		wait_enter();
	}
	say("\nPress Enter to close.\n");
	wait_enter();
	leave(0);
}
