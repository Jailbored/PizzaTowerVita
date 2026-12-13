#ifndef TRANSLATE_H
#define TRANSLATE_H
#include <stdbool.h>
#include <stddef.h>

typedef struct {
	int n;          /* scripts in the game */
	char **text;    /* the C of each, NULL if it has none */
	size_t *len;
	char info[256]; /* aot_info.h */
} Scripts;

bool game_load(const char *datawin);        /* first; the two below use it, also at the same time */
bool translate_scripts(Scripts *s);
bool textures_make(const char *out, bool (*progress)(int done, int total));
#endif
