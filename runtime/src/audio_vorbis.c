/* Vorbis decoding for FMOD's sound data (see audio.c and notes/fmod_banks.md).
 *
 * FMOD stores bare Vorbis packets (u16 length + bytes) with the identification and setup headers
 * left out. stb_vorbis only reads Ogg, so this file includes it and drives its packet decoder
 * directly: a template decoder is opened once per setup header from a tiny in-memory Ogg stream
 * (the three header packets), and every voice gets a clone that shares the template's codebooks,
 * floors, residues and windows and only owns its per-channel buffers. A packet is decoded by
 * pointing stb's segment reader at it. */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define STB_VORBIS_NO_STDIO
#define STB_VORBIS_NO_PUSHDATA_API
#define STB_VORBIS_NO_COMMENTS
#define STB_VORBIS_MAX_CHANNELS 2
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wunused-variable"
#pragma GCC diagnostic ignored "-Wunused-value"
#pragma GCC diagnostic ignored "-Wsign-compare"
#pragma GCC diagnostic ignored "-Wmisleading-indentation"
#pragma GCC diagnostic ignored "-Wunused-but-set-variable"
#endif
#include "../third_party/stb_vorbis/stb_vorbis.c"
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

#include "audio_vorbis.h"

/* ---- Ogg page writer, only for the three header packets */
static uint32_t ogg_crc_table[256];

static void ogg_crc_init(void)
{
	for (uint32_t i = 0; i < 256; i++) {
		uint32_t r = i << 24;
		for (int k = 0; k < 8; k++)
			r = r & 0x80000000u ? (r << 1) ^ 0x04c11db7u : r << 1;
		ogg_crc_table[i] = r;
	}
}

static size_t ogg_page(uint8_t *out, const uint8_t *pkt, size_t len, int flags, uint32_t seq)
{
	int nseg = (int)(len / 255) + 1;
	uint8_t *h = out;
	memcpy(h, "OggS", 4);
	h[4] = 0;
	h[5] = (uint8_t)flags;
	memset(h + 6, 0, 8);          /* granule 0 */
	h[14] = 1; h[15] = h[16] = h[17] = 0;
	for (int i = 0; i < 4; i++) h[18 + i] = (uint8_t)(seq >> (8 * i));
	memset(h + 22, 0, 4);
	h[26] = (uint8_t)nseg;
	size_t rem = len;
	for (int i = 0; i < nseg; i++) {
		h[27 + i] = (uint8_t)(rem >= 255 ? 255 : rem);
		rem -= h[27 + i];
	}
	memcpy(h + 27 + nseg, pkt, len);
	size_t total = 27 + nseg + len;
	uint32_t c = 0;
	for (size_t i = 0; i < total; i++)
		c = (c << 8) ^ ogg_crc_table[((c >> 24) ^ out[i]) & 0xff];
	for (int i = 0; i < 4; i++) h[22 + i] = (uint8_t)(c >> (8 * i));
	return total;
}

VvTemplate *vv_template(const uint8_t *setup, int setup_len, int channels, int rate)
{
	static int crc_ready;
	if (!crc_ready) {
		ogg_crc_init();
		crc_ready = 1;
	}
	uint8_t id[30] = { 1, 'v', 'o', 'r', 'b', 'i', 's', 0, 0, 0, 0 };
	id[11] = (uint8_t)channels;
	for (int i = 0; i < 4; i++) id[12 + i] = (uint8_t)(rate >> (8 * i));
	id[28] = 8 | (11 << 4);   /* block sizes 256 / 2048, as FMOD encodes them */
	id[29] = 1;
	static const uint8_t com[] = { 3, 'v', 'o', 'r', 'b', 'i', 's', 0, 0, 0, 0, 0, 0, 0, 0, 1 };
	size_t cap = 3 * (27 + 255) + 30 + sizeof com + (size_t)setup_len + 64;
	uint8_t *ogg = malloc(cap);
	if (!ogg)
		return NULL;
	size_t n = ogg_page(ogg, id, sizeof id, 2, 0);
	n += ogg_page(ogg + n, com, sizeof com, 0, 1);
	n += ogg_page(ogg + n, setup, (size_t)setup_len, 4, 2);
	int err = 0;
	stb_vorbis *f = stb_vorbis_open_memory(ogg, (int)n, &err, NULL);
	free(ogg);
	if (!f)
		return NULL;
	VvTemplate *t = calloc(1, sizeof *t);
	t->f = f;
	t->channels = channels;
	int longest = 0;
	for (int i = 0; i < f->floor_count; i++)
		if (f->floor_types[i] == 1 && f->floor_config[i].floor1.values > longest)
			longest = f->floor_config[i].floor1.values;
	t->floor_len = longest > 0 ? longest : 1;
	t->mode_bits = ilog(f->mode_count - 1);
	for (int i = 0; i < f->mode_count && i < 64; i++)
		t->mode_long[i] = f->mode_config[i].blockflag;
	return t;
}

/* A decoder for one voice. Shares everything read-only with the template. */
VvDecoder *vv_new(const VvTemplate *t)
{
	VvDecoder *d = calloc(1, sizeof *d);
	if (!d)
		return NULL;
	stb_vorbis *f = malloc(sizeof *f);
	if (!f) {
		free(d);
		return NULL;
	}
	memcpy(f, t->f, sizeof *f);
	int ok = 1;
	for (int i = 0; i < f->channels; i++) {
		f->channel_buffers[i] = malloc(sizeof(float) * (size_t)f->blocksize_1);
		f->previous_window[i] = malloc(sizeof(float) * (size_t)f->blocksize_1 / 2);
		f->finalY[i] = malloc(sizeof(int16) * (size_t)t->floor_len);
		if (!f->channel_buffers[i] || !f->previous_window[i] || !f->finalY[i])
			ok = 0;
	}
	d->f = f;
	d->t = t;
	if (!ok) {
		vv_free(d);
		return NULL;
	}
	vv_reset(d, 1);
	return d;
}

void vv_free(VvDecoder *d)
{
	if (!d)
		return;
	stb_vorbis *f = d->f;
	if (f) {
		for (int i = 0; i < f->channels; i++) {
			free(f->channel_buffers[i]);
			free(f->previous_window[i]);
			free(f->finalY[i]);
		}
		free(f);
	}
	free(d);
}

/* Forget the overlap: the next packet only primes the decoder. at_start = this is packet 0 of the
 * sound (then stb's start-of-stream handling applies, which matches FMOD sample for sample). */
void vv_reset(VvDecoder *d, int at_start)
{
	stb_vorbis *f = d->f;
	f->previous_length = 0;
	f->first_decode = at_start ? 1 : 0;
	f->discard_samples_deferred = 0;
	f->current_loc_valid = 0;
	f->current_loc = 0;
	f->eof = 0;
	f->error = VORBIS__no_error;
	f->channel_buffer_start = f->channel_buffer_end = 0;
}

/* Decodes one packet; returns the number of frames produced (0 for the priming packet, -1 on a
 * bad packet) and points out[c] at each channel's floats (valid until the next call). */
int vv_decode(VvDecoder *d, const uint8_t *pkt, int len, float **out)
{
	stb_vorbis *f = d->f;
	if (len <= 0 || len > 255 * 254)
		return -1;
	int nseg = len / 255 + 1;
	for (int i = 0; i < nseg - 1; i++)
		f->segments[i] = 255;
	f->segments[nseg - 1] = (uint8)(len % 255);
	f->segment_count = nseg;
	f->next_seg = 0;
	f->last_seg = 0;
	f->last_seg_which = -1;
	f->bytes_in_seg = 0;
	f->valid_bits = 0;
	f->acc = 0;
	f->packet_bytes = 0;
	f->page_flag = 0;
	f->end_seg_with_known_loc = -2;
	f->stream = (uint8 *)pkt;
	f->stream_start = (uint8 *)pkt;
	f->stream_end = (uint8 *)pkt + len;
	f->eof = 0;
	f->error = VORBIS__no_error;
	int n, left, right;
	if (!vorbis_decode_packet(f, &n, &left, &right)) {
		f->eof = 0;
		return -1;
	}
	n = vorbis_finish_frame(f, n, left, right);
	for (int i = 0; i < f->channels; i++)
		out[i] = f->channel_buffers[i] + left;
	return n;
}

/* Samples a packet adds to the granule position (needs the previous packet's block size). */
int vv_packet_blocksize(const VvTemplate *t, const uint8_t *pkt)
{
	int m = (pkt[0] >> 1) & ((1 << t->mode_bits) - 1);
	return t->mode_long[m] ? t->f->blocksize_1 : t->f->blocksize_0;
}
