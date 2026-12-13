/* Vorbis packet decoder over stb_vorbis (audio_vorbis.c). */
#ifndef AUDIO_VORBIS_H
#define AUDIO_VORBIS_H

#include <stdint.h>

struct stb_vorbis;

typedef struct VvTemplate {
	struct stb_vorbis *f;
	int channels;
	int floor_len;
	int mode_bits;
	uint8_t mode_long[64];
} VvTemplate;

typedef struct VvDecoder {
	struct stb_vorbis *f;
	const VvTemplate *t;
} VvDecoder;

VvTemplate *vv_template(const uint8_t *setup, int setup_len, int channels, int rate);
VvDecoder *vv_new(const VvTemplate *t);
void vv_free(VvDecoder *d);
void vv_reset(VvDecoder *d, int at_start);
int vv_decode(VvDecoder *d, const uint8_t *pkt, int len, float **out);
int vv_packet_blocksize(const VvTemplate *t, const uint8_t *pkt);

#endif
