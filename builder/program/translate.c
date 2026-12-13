/* What the builder uses of the runtime: the game's scripts as C, one text per script
 * (runtime/src/aot_gen.c), and the texture pack (pack.c). Kept apart from the rest: gm.h does not
 * get along with the system headers. */
#include "aot_gen.h"
#include "translate.h"

#include <stdlib.h>
#include <string.h>

extern bool g_quiet;   /* data.c */

static GameData *gd;

bool game_load(const char *datawin)
{
	g_quiet = true;
	gd = data_load(datawin);
	return gd != NULL;
}

bool textures_make(const char *out, bool (*progress)(int done, int total))
{
	return pack_write(gd, out, progress);
}

static bool take(void *user, int code, const char *c, size_t n)
{
	Scripts *s = user;
	if (code < 0 || code >= s->n || !(s->text[code] = malloc(n + 1)))
		return false;
	memcpy(s->text[code], c, n);
	s->text[code][n] = 0;
	s->len[code] = n;
	return true;
}

bool translate_scripts(Scripts *s)
{
	memset(s, 0, sizeof *s);
	s->n = gd->ncode;
	s->text = calloc((size_t)s->n, sizeof *s->text);
	s->len = calloc((size_t)s->n, sizeof *s->len);
	aot_info_head(gd, gd->datawin_size, s->info, sizeof s->info);
	AotStats st;
	memset(&st, 0, sizeof st);
	return s->text && s->len && aot_translate(gd, take, s, &st);
}
