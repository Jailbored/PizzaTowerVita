/* ptconvert: makes the texture pack (pt.pak) the Vita build loads its
 * graphics from, out of the player's own data.win.
 *
 * usage: ptconvert <game folder or data.win> [output pt.pak]
 *        ptconvert <game folder or data.win> --code <output folder> [--verbose]
 * The pack goes next to data.win unless an output path is given. --code writes the
 * game's scripts translated to C (aot_gen.c) into the folder, to be compiled into a
 * code file.
 */
#include "aot_gen.h"
#include "gm.h"
#include <stdio.h>
#include <string.h>
#include <time.h>

static bool progress(int done, int total)
{
	printf("\r  %3d%%", done * 100 / total);
	fflush(stdout);
	if (done == total)
		printf("\n");
	return true;
}

int main(int argc, char **argv)
{
	if (argc < 2) {
		fprintf(stderr, "usage: %s <game folder or data.win> [output pt.pak]\n", argv[0]);
		return 1;
	}
	char in[1024], out[1024];
	const char *a = argv[1];
	size_t n = strlen(a);
	if (n > 4 && (strcmp(a + n - 4, ".win") == 0 || strcmp(a + n - 4, ".WIN") == 0))
		snprintf(in, sizeof in, "%s", a);
	else
		snprintf(in, sizeof in, "%s/data.win", a);
	if (argc > 2) {
		snprintf(out, sizeof out, "%s", argv[2]);
	} else {
		snprintf(out, sizeof out, "%s", in);
		char *slash = strrchr(out, '/'), *bs = strrchr(out, '\\');
		if (bs > slash)
			slash = bs;
		if (slash)
			snprintf(slash + 1, sizeof out - (slash + 1 - out), "pt.pak");
		else
			snprintf(out, sizeof out, "pt.pak");
	}
	if (argc > 3 && strcmp(argv[2], "--code") == 0) {
		printf("reading %s\n", in);
		GameData *gd = data_load(in);
		if (!gd)
			return 1;
		AotStats st;
		memset(&st, 0, sizeof st);
		st.verbose = argc > 4 && strcmp(argv[4], "--verbose") == 0;
		clock_t t0 = clock();
		if (!aot_generate(gd, gd->datawin_size, argv[3], 1 << 20, &st))
			return 1;
		printf("%d code entries translated (%d keep locals in the frame), %d left to the interpreter, in %.1f s\n",
		       st.translated, st.map_locals, st.skipped, (double)(clock() - t0) / CLOCKS_PER_SEC);
		return 0;
	}
	printf("reading %s\n", in);
	GameData *gd = data_load(in);
	if (!gd)
		return 1;
	printf("%d texture pages, %d images; writing %s\n", gd->npages, gd->nitems, out);
	clock_t t0 = clock();
	if (!pack_write(gd, out, progress)) {
		fprintf(stderr, "writing %s failed (is the disk full?)\n", out);
		remove(out);
		return 1;
	}
	printf("done in %.0f s\n", (double)(clock() - t0) / CLOCKS_PER_SEC);
	return 0;
}
