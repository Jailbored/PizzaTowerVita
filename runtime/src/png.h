#ifndef PNG_ROWS_H
#define PNG_ROWS_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* gets each row from the top: w pixels, bytes r, g, b, a */
typedef void (*PngRow)(void *user, int y, const uint8_t *rgba);

bool png_size(const uint8_t *d, size_t len, int *w, int *h);
bool png_rows(uint8_t *d, size_t len, PngRow cb, void *user);   /* changes the file data */

#endif
