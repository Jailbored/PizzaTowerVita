/* Decoder for GameMaker's QOI variant ("fioq" header, pre-1.0 QOI op set).
 * Built as a DLL for the Python tools and reused as-is by the Vita runtime.
 *
 * Header: "fioq", u16 width, u16 height, u32 data length, then the op stream.
 * Output is RGBA8, row-major.
 */
#include <stdint.h>
#include <string.h>

#if defined(_WIN32) && !defined(GM_QOI_STATIC)
#define EXPORT __declspec(dllexport)
#else
#define EXPORT
#endif

/* GameMaker's variant stores DIFF fields as two's-complement values, not with
 * the +bias of later QOI versions. */
static int sx(int v, int bits)
{
	int sign = 1 << (bits - 1);
	return (v ^ sign) - sign;
}

EXPORT int gm_qoi_decode(const uint8_t *in, int in_len, uint8_t *out, int out_len)
{
	if (in_len < 12 || memcmp(in, "fioq", 4) != 0)
		return -1;
	int w = in[4] | (in[5] << 8);
	int h = in[6] | (in[7] << 8);
	int data_len = in[8] | (in[9] << 8) | (in[10] << 16) | ((uint32_t)in[11] << 24);
	int npx = w * h;
	if (out_len < npx * 4 || 12 + data_len > in_len)
		return -2;

	const uint8_t *p = in + 12;
	const uint8_t *end = p + data_len;
	uint8_t index[64][4];
	memset(index, 0, sizeof(index));
	uint8_t r = 0, g = 0, b = 0, a = 255;

	for (int i = 0; i < npx; i++) {
		int run = 0;
		if (p < end) {
			int b1 = *p++;
			if ((b1 & 0xc0) == 0x00) {          /* INDEX */
				uint8_t *c = index[b1 & 0x3f];
				r = c[0]; g = c[1]; b = c[2]; a = c[3];
			} else if ((b1 & 0xe0) == 0x40) {   /* RUN_8 */
				run = b1 & 0x1f;
			} else if ((b1 & 0xe0) == 0x60) {   /* RUN_16 */
				run = (((b1 & 0x1f) << 8) | *p++) + 32;
			} else if ((b1 & 0xc0) == 0x80) {   /* DIFF_8: three signed 2-bit fields */
				r += sx((b1 >> 4) & 3, 2);
				g += sx((b1 >> 2) & 3, 2);
				b += sx(b1 & 3, 2);
			} else if ((b1 & 0xe0) == 0xc0) {   /* DIFF_16: signed 5, 4, 4 bits */
				int b2 = *p++;
				r += sx(b1 & 0x1f, 5);
				g += sx(b2 >> 4, 4);
				b += sx(b2 & 0x0f, 4);
			} else if ((b1 & 0xf0) == 0xe0) {   /* DIFF_24: four signed 5-bit fields */
				int b2 = *p++, b3 = *p++;
				int m = (b1 << 16) | (b2 << 8) | b3;
				r += sx((m >> 15) & 0x1f, 5);
				g += sx((m >> 10) & 0x1f, 5);
				b += sx((m >> 5) & 0x1f, 5);
				a += sx(m & 0x1f, 5);
			} else {                             /* COLOR */
				if (b1 & 8) r = *p++;
				if (b1 & 4) g = *p++;
				if (b1 & 2) b = *p++;
				if (b1 & 1) a = *p++;
			}
			uint8_t *c = index[(r ^ g ^ b ^ a) & 63];
			c[0] = r; c[1] = g; c[2] = b; c[3] = a;
		} else {
			run = npx;                           /* the data ended: the last pixel repeats */
		}
		const uint8_t px[4] = { r, g, b, a };
		memcpy(out + (size_t)i * 4, px, 4);
		if (run > 0) {                          /* runs are most of a page */
			if (run > npx - 1 - i)
				run = npx - 1 - i;
			uint32_t v;
			memcpy(&v, px, 4);
			uint8_t *o = out + ((size_t)i + 1) * 4;
			for (int k = 0; k < run; k++)
				memcpy(o + (size_t)k * 4, &v, 4);
			i += run;
		}
	}
	return w | (h << 16);
}
