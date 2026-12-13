#ifndef TTF_H
#define TTF_H
#include <stdbool.h>
#include <stdint.h>

/* TrueType outlines (no hinting), for the languages whose letters come from lang/fonts */
typedef struct Ttf Ttf;

Ttf *ttf_open(const char *path);
void ttf_close(Ttf *t);
/* reads the outlines of these characters in one go through the file; others are read when
 * they are first drawn */
void ttf_want(Ttf *t, const int *chars, int n);
int ttf_glyph(Ttf *t, int ch);   /* 0 = not in the font */
/* in font units */
void ttf_metrics(Ttf *t, int *upm, int *ascent, int *descent, int *gap);
int ttf_advance(Ttf *t, int glyph);
/* coverage of a glyph at `scale` pixels per font unit (malloc'd w * h bytes), placed at
 * (*x, *y) from the pen position on the baseline, y down; NULL for an empty one */
uint8_t *ttf_render(Ttf *t, int glyph, float scale, int *x, int *y, int *w, int *h);

#endif
