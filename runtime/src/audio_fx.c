/* DSP effects for the sound player (see audio_fx.h). */
#include "audio_fx.h"

#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define PI_F 3.14159265358979f
#define TWO_PI_F 6.28318530717959f

static float dbl(float db) { return db <= -80.0f ? 0.0f : powf(10.0f, db / 20.0f); }
static float clampf(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }

/* ------------------------------------------------------------------ biquads (RBJ cookbook) */

typedef struct { float b0, b1, b2, a1, a2; float z1[2], z2[2]; } Bq;

enum { BQ_LP, BQ_HP, BQ_PEAK, BQ_LSHELF, BQ_HSHELF, BQ_BP, BQ_NOTCH, BQ_AP, BQ_LP1, BQ_HP1 };

static void bq_set(Bq *q, int kind, float f, float Q, float gain_db, int rate)
{
	f = clampf(f, 10.0f, 0.49f * (float)rate);
	Q = clampf(Q, 0.05f, 30.0f);
	float w = TWO_PI_F * f / (float)rate, c = cosf(w), sn = sinf(w), al = sn / (2.0f * Q);
	float A = powf(10.0f, gain_db / 40.0f), sa = 2.0f * sqrtf(A) * al;
	float b0 = 1, b1 = 0, b2 = 0, a0 = 1, a1 = 0, a2 = 0;
	switch (kind) {
	case BQ_LP: b0 = (1 - c) / 2; b1 = 1 - c; b2 = b0; a0 = 1 + al; a1 = -2 * c; a2 = 1 - al; break;
	case BQ_HP: b0 = (1 + c) / 2; b1 = -(1 + c); b2 = b0; a0 = 1 + al; a1 = -2 * c; a2 = 1 - al; break;
	case BQ_PEAK: b0 = 1 + al * A; b1 = -2 * c; b2 = 1 - al * A; a0 = 1 + al / A; a1 = -2 * c; a2 = 1 - al / A; break;
	case BQ_LSHELF:
		b0 = A * ((A + 1) - (A - 1) * c + sa); b1 = 2 * A * ((A - 1) - (A + 1) * c); b2 = A * ((A + 1) - (A - 1) * c - sa);
		a0 = (A + 1) + (A - 1) * c + sa; a1 = -2 * ((A - 1) + (A + 1) * c); a2 = (A + 1) + (A - 1) * c - sa;
		break;
	case BQ_HSHELF:
		b0 = A * ((A + 1) + (A - 1) * c + sa); b1 = -2 * A * ((A - 1) + (A + 1) * c); b2 = A * ((A + 1) + (A - 1) * c - sa);
		a0 = (A + 1) - (A - 1) * c + sa; a1 = 2 * ((A - 1) - (A + 1) * c); a2 = (A + 1) - (A - 1) * c - sa;
		break;
	case BQ_BP: b0 = al; b1 = 0; b2 = -al; a0 = 1 + al; a1 = -2 * c; a2 = 1 - al; break;
	case BQ_NOTCH: b0 = 1; b1 = -2 * c; b2 = 1; a0 = 1 + al; a1 = -2 * c; a2 = 1 - al; break;
	case BQ_AP: b0 = 1 - al; b1 = -2 * c; b2 = 1 + al; a0 = 1 + al; a1 = -2 * c; a2 = 1 - al; break;
	case BQ_LP1: {   /* one pole, as a biquad */
		float k = tanf(w / 2);
		b0 = k / (1 + k); b1 = b0; b2 = 0; a0 = 1; a1 = (k - 1) / (k + 1); a2 = 0;
		break;
	}
	case BQ_HP1: {
		float k = tanf(w / 2);
		b0 = 1 / (1 + k); b1 = -b0; b2 = 0; a0 = 1; a1 = (k - 1) / (k + 1); a2 = 0;
		break;
	}
	}
	q->b0 = b0 / a0;
	q->b1 = b1 / a0;
	q->b2 = b2 / a0;
	q->a1 = a1 / a0;
	q->a2 = a2 / a0;
}

static void bq_run(Bq *q, int ch, const float *in, float *out, int n)
{
	float z1 = q->z1[ch], z2 = q->z2[ch];
	const float b0 = q->b0, b1 = q->b1, b2 = q->b2, a1 = q->a1, a2 = q->a2;
	for (int i = 0; i < n; i++) {
		float x = in[i], y = b0 * x + z1;
		z1 = b1 * x - a1 * y + z2;
		z2 = b2 * x - a2 * y;
		out[i] = y;
	}
	if (fabsf(z1) < 1e-20f)
		z1 = 0;   /* no denormals */
	if (fabsf(z2) < 1e-20f)
		z2 = 0;
	q->z1[ch] = z1;
	q->z2[ch] = z2;
}

/* ------------------------------------------------------------------ real FFT */

typedef struct {
	int n;           /* real size */
	float *tw[2];    /* complex FFT twiddles per stage from length 8 up, (re, im) pairs: [0] forward, [1] inverse */
	int *rev;
	float *tc, *ts;  /* split twiddles for the real <-> complex step */
} Fft;

static int fft_init(Fft *f, int n)
{
	int h = n / 2;
	f->n = n;
	f->tw[0] = malloc(sizeof(float) * (size_t)(2 * h));
	f->tw[1] = malloc(sizeof(float) * (size_t)(2 * h));
	f->rev = malloc(sizeof(int) * (size_t)h);
	f->tc = malloc(sizeof(float) * (size_t)h);
	f->ts = malloc(sizeof(float) * (size_t)h);
	if (!f->tw[0] || !f->tw[1] || !f->rev || !f->tc || !f->ts)
		return 0;
	for (int i = 0; i < h; i++) {
		f->tc[i] = cosf(TWO_PI_F * (float)i / (float)n);
		f->ts[i] = sinf(TWO_PI_F * (float)i / (float)n);
		int r = 0;
		for (int b = 1, k = i; b < h; b <<= 1, k >>= 1)
			r = (r << 1) | (k & 1);
		f->rev[i] = r;
	}
	int o = 0;
	for (int len = 8; len <= h; len <<= 1)
		for (int k = 0; k < len / 2; k++, o += 2) {
			float c = cosf(TWO_PI_F * (float)k / (float)len), sn = sinf(TWO_PI_F * (float)k / (float)len);
			f->tw[0][o] = c;
			f->tw[0][o + 1] = -sn;
			f->tw[1][o] = c;
			f->tw[1][o + 1] = sn;
		}
	return 1;
}

static void fft_free(Fft *f)
{
	free(f->tw[0]);
	free(f->tw[1]);
	free(f->rev);
	free(f->tc);
	free(f->ts);
}

/* in-place complex FFT of size h (interleaved re/im, h >= 8); sign -1 forward, +1 inverse (unscaled) */
static void cfft(const Fft *f, float *x, int sign)
{
	int h = f->n / 2;
	for (int i = 0; i < h; i++) {
		int j = f->rev[i];
		if (j > i) {
			float tr = x[2 * i], ti = x[2 * i + 1];
			x[2 * i] = x[2 * j];
			x[2 * i + 1] = x[2 * j + 1];
			x[2 * j] = tr;
			x[2 * j + 1] = ti;
		}
	}
	/* lengths 2 and 4 together: their twiddles are 1 and -+i */
	float si = sign < 0 ? 1.0f : -1.0f;
	for (int i = 0; i < 2 * h; i += 8) {
		float *v = x + i;
		float a0r = v[0] + v[2], a0i = v[1] + v[3], a1r = v[0] - v[2], a1i = v[1] - v[3];
		float b0r = v[4] + v[6], b0i = v[5] + v[7], b1r = v[4] - v[6], b1i = v[5] - v[7];
		/* b1 times -i (forward) or +i (inverse) */
		float tr = b1i * si, ti = -b1r * si;
		v[0] = a0r + b0r;
		v[1] = a0i + b0i;
		v[4] = a0r - b0r;
		v[5] = a0i - b0i;
		v[2] = a1r + tr;
		v[3] = a1i + ti;
		v[6] = a1r - tr;
		v[7] = a1i - ti;
	}
	const float *tw = f->tw[sign < 0 ? 0 : 1];
	for (int len = 8; len <= h; len <<= 1) {
		int half = len / 2;
		for (int i = 0; i < h; i += len) {
			float *a = x + 2 * i, *b = a + 2 * half;
			const float *w = tw;
			for (int k = 0; k < half; k++, a += 2, b += 2, w += 2) {
				float tr = b[0] * w[0] - b[1] * w[1], ti = b[0] * w[1] + b[1] * w[0];
				b[0] = a[0] - tr;
				b[1] = a[1] - ti;
				a[0] += tr;
				a[1] += ti;
			}
		}
		tw += 2 * half;
	}
}

/* real x[n] -> spectrum re[0..n/2], im[0..n/2] (unscaled, e^-i) */
static void rfft(const Fft *f, const float *x, float *work, float *re, float *im)
{
	int n = f->n, h = n / 2;
	memcpy(work, x, sizeof(float) * (size_t)n);
	cfft(f, work, -1);
	re[0] = work[0] + work[1];
	im[0] = 0;
	re[h] = work[0] - work[1];
	im[h] = 0;
	for (int k = 1; k < h; k++) {
		float ar = work[2 * k], ai = work[2 * k + 1], br = work[2 * (h - k)], bi = -work[2 * (h - k) + 1];
		float er = 0.5f * (ar + br), ei = 0.5f * (ai + bi);   /* even part */
		float or_ = 0.5f * (ai - bi), oi = -0.5f * (ar - br); /* odd part (times -i) */
		float c = f->tc[k], s = -f->ts[k];
		re[k] = er + (or_ * c - oi * s);
		im[k] = ei + (or_ * s + oi * c);
	}
}

/* spectrum re/im[0..n/2] -> real x[n] with x = sum over both halves (unscaled, e^+i) */
static void irfft(const Fft *f, const float *re, const float *im, float *work, float *x)
{
	int n = f->n, h = n / 2;
	for (int k = 0; k < h; k++) {
		float ar = re[k], ai = im[k], br = re[h - k], bi = -im[h - k];
		float er = ar + br, ei = ai + bi;
		float dr = ar - br, di = ai - bi;
		float c = f->tc[k], s = f->ts[k];
		float or_ = dr * c - di * s, oi = dr * s + di * c;
		work[2 * k] = er - oi;
		work[2 * k + 1] = ei + or_;
	}
	cfft(f, work, 1);
	for (int k = 0; k < h; k++) {
		x[2 * k] = work[2 * k];
		x[2 * k + 1] = work[2 * k + 1];
	}
}

/* fast atan2 and sin/cos for the phase vocoder (errors far below what the ear notices) */
static float fast_atan2(float y, float x)
{
	float ax = fabsf(x), ay = fabsf(y);
	if (ax < 1e-30f && ay < 1e-30f)
		return 0;
	float a = ax > ay ? ay / ax : ax / ay, s = a * a;
	float r = ((-0.0464964749f * s + 0.15931422f) * s - 0.327622764f) * s * a + a;
	if (ay > ax)
		r = 1.57079637f - r;
	if (x < 0)
		r = PI_F - r;
	return y < 0 ? -r : r;
}

static void fast_sincos(float a, float *s, float *c)
{
	/* a in [-pi, pi] */
	float x = a, x2;
	int flip = 0;
	if (x > 1.57079637f) {
		x = PI_F - x;
		flip = 1;
	} else if (x < -1.57079637f) {
		x = -PI_F - x;
		flip = 1;
	}
	x2 = x * x;
	*s = x * (1.0f + x2 * (-0.166666667f + x2 * (0.00833333333f + x2 * (-0.000198412698f + x2 * 2.75573e-6f))));
	float cc = 1.0f + x2 * (-0.5f + x2 * (0.0416666667f + x2 * (-0.00138888889f + x2 * 2.48016e-5f)));
	*c = flip ? -cc : cc;
}

static float wrap_pi(float p)   /* to [-pi, pi] (no fmodf: it was a third of the vocoder's time) */
{
	float n = p * (1.0f / TWO_PI_F);
	int k = (int)(n + (n >= 0 ? 0.5f : -0.5f));
	return p - (float)k * TWO_PI_F;
}

/* ------------------------------------------------------------------ pitch shifter
 * FMOD's pitch shifter is an FFT phase vocoder; this is Bernsee's smbPitchShift (FFT 1024,
 * 4x overlap). Checked against the game's DLL: same pitch ratio (1.45 measured 1.451), close
 * spectra; the fine phase detail differs, as between any two vocoders. */

typedef struct {
	float *inF, *outF, *acc, *last, *sum, *mag, *frq, *smag, *sfrq;
	int rover;
} PsChan;

typedef struct {
	int n, step, osamp, latency;
	Fft fft;
	float *win, *work, *re, *im, *buf;
	PsChan ch[2];
	int silent;
} Ps;

static Ps *ps_new(int size)
{
	int n = 256;
	while (n < size && n < 4096)
		n <<= 1;
	Ps *p = calloc(1, sizeof *p);
	if (!p)
		return NULL;
	p->n = n;
	p->osamp = 4;
	p->step = n / p->osamp;
	p->latency = n - p->step;
	int h = n / 2 + 1;
	if (!fft_init(&p->fft, n))
		return NULL;
	p->win = malloc(sizeof(float) * (size_t)n);
	p->work = malloc(sizeof(float) * (size_t)n);
	p->buf = malloc(sizeof(float) * (size_t)n);
	p->re = malloc(sizeof(float) * (size_t)h);
	p->im = malloc(sizeof(float) * (size_t)h);
	for (int i = 0; i < n; i++)
		p->win[i] = 0.5f - 0.5f * cosf(TWO_PI_F * (float)i / (float)n);
	for (int c = 0; c < 2; c++) {
		PsChan *q = &p->ch[c];
		q->inF = calloc((size_t)n, sizeof(float));
		q->outF = calloc((size_t)n, sizeof(float));
		q->acc = calloc((size_t)(2 * n), sizeof(float));
		q->last = calloc((size_t)h, sizeof(float));
		q->sum = calloc((size_t)h, sizeof(float));
		q->mag = calloc((size_t)h, sizeof(float));
		q->frq = calloc((size_t)h, sizeof(float));
		q->smag = calloc((size_t)h, sizeof(float));
		q->sfrq = calloc((size_t)h, sizeof(float));
		q->rover = p->latency;
	}
	return p;
}

static void ps_free(Ps *p)
{
	fft_free(&p->fft);
	free(p->win);
	free(p->work);
	free(p->buf);
	free(p->re);
	free(p->im);
	for (int c = 0; c < 2; c++) {
		PsChan *q = &p->ch[c];
		free(q->inF);
		free(q->outF);
		free(q->acc);
		free(q->last);
		free(q->sum);
		free(q->mag);
		free(q->frq);
		free(q->smag);
		free(q->sfrq);
	}
	free(p);
}

static void ps_frame(Ps *p, PsChan *q, float pitch)
{
	int n = p->n, h = n / 2;
	float expct = TWO_PI_F * (float)p->step / (float)n, osamp = (float)p->osamp;
	for (int k = 0; k < n; k++)
		p->buf[k] = q->inF[k] * p->win[k];
	rfft(&p->fft, p->buf, p->work, p->re, p->im);
	/* analysis: true frequency of each bin, in bins */
	for (int k = 0; k <= h; k++) {
		float re = p->re[k], im = p->im[k];
		float mag = 2.0f * sqrtf(re * re + im * im), ph = fast_atan2(im, re);
		float d = wrap_pi(ph - q->last[k] - (float)k * expct);
		q->last[k] = ph;
		q->mag[k] = mag;
		q->frq[k] = (float)k + d * osamp / TWO_PI_F;
	}
	/* shift */
	memset(q->smag, 0, sizeof(float) * (size_t)(h + 1));
	memset(q->sfrq, 0, sizeof(float) * (size_t)(h + 1));
	for (int k = 0; k <= h; k++) {
		int j = (int)((float)k * pitch + 0.5f);   /* FMOD rounds where Bernsee truncates (matches its levels) */
		if (j <= h) {
			q->smag[j] += q->mag[k];
			q->sfrq[j] = q->frq[k] * pitch;
		}
	}
	/* synthesis */
	for (int k = 0; k <= h; k++) {
		if (q->smag[k] == 0) {   /* empty bin: its phase stays put (sfrq 0 cancels k * expct) */
			p->re[k] = p->im[k] = 0;
			continue;
		}
		float d = q->sfrq[k] - (float)k;
		q->sum[k] = wrap_pi(q->sum[k] + (float)k * expct + TWO_PI_F * d / osamp);
		float s, c;
		fast_sincos(q->sum[k], &s, &c);
		p->re[k] = q->smag[k] * c;
		p->im[k] = q->smag[k] * s;
	}
	/* one-sided inverse: the vocoder keeps only the real part of a one-sided spectrum, which
	 * is half the two-sided (hermitian) inverse for every bin but DC and Nyquist, which the
	 * hermitian inverse has once (halving them lost the sub-bass of bellcollect by 6 dB) */
	p->re[0] *= 2.0f;
	p->re[h] *= 2.0f;
	/* and of those two only the real part counts: the inverse below would turn their imaginary
	 * parts (the DC bin's phase drifts once the pitch moves) into a loud 24 kHz tone, the crunch
	 * on bellcollect, whose sound is mostly sub-bass */
	p->im[0] = 0;
	p->im[h] = 0;
	irfft(&p->fft, p->re, p->im, p->work, p->buf);
	float g = 2.0f / ((float)h * osamp) * 0.5f;
	for (int k = 0; k < n; k++)
		q->acc[k] += p->win[k] * p->buf[k] * g;
	memcpy(q->outF, q->acc, sizeof(float) * (size_t)p->step);
	memmove(q->acc, q->acc + p->step, sizeof(float) * (size_t)(2 * n - p->step));
	memset(q->acc + 2 * n - p->step, 0, sizeof(float) * (size_t)p->step);
	memmove(q->inF, q->inF + p->step, sizeof(float) * (size_t)p->latency);
}

static void ps_run(Ps *p, float pitch, float *x, int nfr, int c)
{
	PsChan *q = &p->ch[c];
	for (int i = 0; i < nfr; i++) {
		q->inF[q->rover] = x[i];
		x[i] = q->outF[q->rover - p->latency];
		if (++q->rover >= p->n) {
			q->rover = p->latency;
			ps_frame(p, q, pitch);
		}
	}
}

/* ------------------------------------------------------------------ delay-line effects */

typedef struct {
	float *line[2];
	int len, pos;
	float phase;    /* LFO */
	float peak;
	int silent;
} Dl;

static int dl_init(Dl *d, int len)
{
	d->len = len < 4 ? 4 : len;
	for (int c = 0; c < 2; c++) {
		d->line[c] = calloc((size_t)d->len, sizeof(float));
		if (!d->line[c])
			return 0;
	}
	return 1;
}

static float dl_read(const Dl *d, int c, float delay)   /* delay in samples, fractional */
{
	float rp = (float)d->pos - delay;
	while (rp < 0)
		rp += (float)d->len;
	int i0 = (int)rp;
	float fr = rp - (float)i0;
	int i1 = i0 + 1 >= d->len ? 0 : i0 + 1;
	return d->line[c][i0] + (d->line[c][i1] - d->line[c][i0]) * fr;
}

/* ------------------------------------------------------------------ reverb (I3DL2 style)
 * Shaped on FMOD's SFX reverb (measured with the game's DLL): the two input channels are summed;
 * early reflections are a dense burst of equal-strength taps from the early delay to about
 * 140 ms with about the input's energy, unfiltered, decorrelated between the outputs; the late
 * tail starts at early + late delay, its level barely depends on the decay time, and it goes
 * through the high cut; early/late mix 50 puts each 3 dB down. */

#define RV_LINES 4
#define RV_TAPS 20
#define RV_ONSET 8
typedef struct {
	float *pre;
	int pre_len, pre_pos;
	float *ln[RV_LINES];
	int len[RV_LINES], pos[RV_LINES];
	float lp[RV_LINES];
	int tap[2][RV_TAPS];      /* early taps: samples after the early delay */
	float tapg[2][RV_TAPS];
	int otap[2][RV_ONSET];    /* late onset taps: samples after the late delay */
	float otapg[2][RV_ONSET];
	Bq hicut, lshelf;
	float key[13];
	float g[RV_LINES], damp[RV_LINES];
	int silent;
	float tmp[2048], tmpr[2048];
} Rv;

static void rv_tune(Rv *r, const float *p, int rate)
{
	float decay = clampf(p[0], 100, 20000) * 0.001f, hfr = clampf(p[4], 10, 100) * 0.01f;
	for (int i = 0; i < RV_LINES; i++) {
		float dt = (float)r->len[i] / (float)rate;
		r->g[i] = powf(10.0f, -3.0f * dt / decay);
		/* high frequencies (at the HF reference) decay hfr times as fast: a one-pole low pass in
		 * the loop whose gain there makes up the difference */
		float ghf = powf(10.0f, -3.0f * dt / (decay * hfr)) / r->g[i];
		float w = TWO_PI_F * clampf(p[3], 20, 20000) / (float)rate, lo = 0, hi = 0.99f;
		for (int it = 0; it < 24; it++) {
			float a = 0.5f * (lo + hi);
			float mag = (1 - a) / sqrtf(1 - 2 * a * cosf(w) + a * a);
			if (mag > ghf)
				lo = a;
			else
				hi = a;
		}
		r->damp[i] = 0.5f * (lo + hi) * 0.5f;   /* FMOD's tail is brighter than the full amount */
	}
	bq_set(&r->hicut, BQ_LP1, clampf(p[9], 20, 20000), 0.7071f, 0, rate);
	bq_set(&r->lshelf, BQ_LSHELF, clampf(p[7], 20, 1000), 0.7071f, clampf(p[8], -36, 12), rate);
	memcpy(r->key, p, sizeof r->key);
}

static void rv_free(Rv *r);

static Rv *rv_new(const float *p, int np, int rate)
{
	Rv *r = calloc(1, sizeof *r);
	if (!r)
		return NULL;
	static const float base_ms[RV_LINES] = { 29.7f, 37.1f, 41.1f, 43.7f };
	float dens = np > 6 ? clampf(p[6], 0, 100) : 100;
	for (int i = 0; i < RV_LINES; i++) {
		r->len[i] = (int)(base_ms[i] * (0.6f + 0.4f * dens / 100.0f) * 0.001f * (float)rate);
		r->ln[i] = calloc((size_t)r->len[i], sizeof(float));
		if (!r->ln[i]) {
			rv_free(r);
			return NULL;
		}
	}
	/* early taps: 12 at full strength over the first 40 ms, 5 a little weaker to 80 ms, 3 fading
	 * out to 120 ms (energy about 0.93, spread in time like FMOD's); the second output starts
	 * 5 ms later */
	uint32_t seed = 0x2545F491u;
	for (int c = 0; c < 2; c++)
		for (int k = 0; k < RV_TAPS; k++) {
			float t0, t1, a;
			if (k < 12) {
				t0 = 40.0f * (float)k / 12.0f;
				t1 = 40.0f * (float)(k + 1) / 12.0f;
				a = 0.24f;
			} else if (k < 17) {
				t0 = 40.0f + 40.0f * (float)(k - 12) / 5.0f;
				t1 = t0 + 8.0f;
				a = 0.22f;
			} else {
				t0 = 80.0f + 13.3f * (float)(k - 17);
				t1 = t0 + 13.3f;
				a = k == 17 ? 0.2f : k == 18 ? 0.15f : 0.12f;
			}
			seed = seed * 1664525u + 1013904223u;
			float u = (float)(seed >> 8) / 16777216.0f;
			float ms = k == 0 ? 0.0f : t0 + (t1 - t0) * u;
			r->tap[c][k] = (int)((ms + (c ? 5.0f : 0.0f)) * 0.001f * (float)rate);
			r->tapg[c][k] = (seed & 0x80) ? a : -a;
		}
	/* the late part starts with a burst (FMOD's first 100 ms of tail sit well above its decay) */
	for (int c = 0; c < 2; c++)
		for (int k = 0; k < RV_ONSET; k++) {
			seed = seed * 1664525u + 1013904223u;
			float u = (float)(seed >> 8) / 16777216.0f, a = 0.35f * expf(-0.25f * (float)k);
			r->otap[c][k] = (int)((12.5f * ((float)k + u) + (c ? 3.0f : 0.0f)) * 0.001f * (float)rate);
			r->otapg[c][k] = (seed & 0x80) ? a : -a;
		}
	r->pre_len = (int)(0.56f * (float)rate);   /* early 300 ms + late 100 ms + 145 ms of taps at most */
	r->pre = calloc((size_t)r->pre_len, sizeof(float));
	if (!r->pre) {
		rv_free(r);
		return NULL;
	}
	float q[13] = { 1500, 20, 40, 5000, 50, 100, 100, 250, 0, 5000, 50, -6, 0 };
	for (int i = 0; i < np && i < 13; i++)
		q[i] = p[i];
	rv_tune(r, q, rate);
	return r;
}

static void rv_free(Rv *r)
{
	for (int i = 0; i < RV_LINES; i++)
		free(r->ln[i]);
	free(r->pre);
	free(r);
}

/* early (and, mirrored, late) part's gain for the early/late mix: 0 dB at 0, -0.5 at 25, -3 at 50,
 * -10 at 75, off at 100 */
static float rv_mixgain(float m)
{
	static const float tab[5] = { 1.0f, 0.944f, 0.708f, 0.316f, 0.0f };
	m = clampf(m, 0, 100) / 25.0f;
	int i = (int)m;
	if (i >= 4)
		return 0;
	return tab[i] + (tab[i + 1] - tab[i]) * (m - (float)i);
}

static int rv_run(Rv *r, const float *p, int np, float *L, float *R, int n, int chans, int rate, int silent_in)
{
	float q[13] = { 1500, 20, 40, 5000, 50, 100, 100, 250, 0, 5000, 50, -6, 0 };
	for (int i = 0; i < np && i < 13; i++)
		q[i] = p[i];
	if (memcmp(q, r->key, sizeof q) != 0)
		rv_tune(r, q, rate);
	float wet = dbl(q[11]), dry = dbl(q[12]);
	float eg = rv_mixgain(q[10]) * wet, lg = rv_mixgain(100 - q[10]) * wet;
	int e_d = (int)(clampf(q[1], 0, 300) * 0.001f * (float)rate);
	int l_d = e_d + (int)(clampf(q[2], 0, 100) * 0.001f * (float)rate);
	float diff = clampf(q[5], 0, 100) * 0.01f;
	/* LATE_SCALE: the tail's level against FMOD's (its first 100 ms -8.4 dB under the input's energy) */
	const float LATE_SCALE = 0.157f;
	for (int i0 = 0; i0 < n; i0 += 2048) {
		int m = n - i0 < 2048 ? n - i0 : 2048;
		float *in = r->tmp;
		for (int i = 0; i < m; i++)
			in[i] = chans == 2 ? L[i0 + i] + R[i0 + i] : L[i0 + i];
		bq_run(&r->lshelf, 0, in, in, m);
		for (int i = 0; i < m; i++) {
			r->pre[r->pre_pos] = in[i];
			int base = r->pre_pos - e_d, b = r->pre_pos - l_d;
			if (b < 0)
				b += r->pre_len;
			float early[2] = { 0, 0 };
			for (int c = 0; c < 2; c++)
				for (int k = 0; k < RV_TAPS; k++) {
					int a = base - r->tap[c][k];
					if (a < 0)
						a += r->pre_len;
					early[c] += r->pre[a] * r->tapg[c][k];
				}
			if (++r->pre_pos >= r->pre_len)
				r->pre_pos = 0;
			float late_in = r->pre[b], onset[2] = { 0, 0 };
			for (int c = 0; c < 2; c++)
				for (int k = 0; k < RV_ONSET; k++) {
					int a = b - r->otap[c][k];
					if (a < 0)
						a += r->pre_len;
					onset[c] += r->pre[a] * r->otapg[c][k];
				}
			float o[RV_LINES], s = 0;
			for (int k = 0; k < RV_LINES; k++) {
				o[k] = r->ln[k][r->pos[k]];
				s += o[k];
			}
			s *= 0.5f * diff + (1 - diff) * 0.25f;   /* Householder-like mixing, softer at low diffusion */
			float outL = 0, outR = 0;
			for (int k = 0; k < RV_LINES; k++) {
				float v = (o[k] - s) * r->g[k];
				r->lp[k] = v * (1 - r->damp[k]) + r->lp[k] * r->damp[k];
				float wv = r->lp[k] + late_in;
				if (fabsf(wv) < 1e-20f)
					wv = 0;
				r->ln[k][r->pos[k]] = wv;
				if (++r->pos[k] >= r->len[k])
					r->pos[k] = 0;
				if (k & 1)
					outR += o[k];
				else
					outL += o[k];
			}
			r->tmp[i] = outL * LATE_SCALE + onset[0];   /* (in[] is used up) */
			int j = i0 + i;
			float dl = L[j], dr = chans == 2 ? R[j] : L[j];
			L[j] = dl * dry + early[0] * eg;
			if (chans == 2)
				R[j] = dr * dry + early[1] * eg;
			r->tmpr[i] = outR * LATE_SCALE + onset[1];
		}
		bq_run(&r->hicut, 0, r->tmp, r->tmp, m);
		bq_run(&r->hicut, 1, r->tmpr, r->tmpr, m);
		for (int i = 0; i < m; i++) {
			L[i0 + i] += r->tmp[i] * lg;
			if (chans == 2)
				R[i0 + i] += r->tmpr[i] * lg;
		}
	}
	if (silent_in)
		r->silent += n;
	else
		r->silent = 0;
	return r->silent < (int)(clampf(q[0], 100, 20000) * 0.0012f * (float)rate) + l_d + r->pre_len / 4;
}

/* ------------------------------------------------------------------ the effect object */

struct FxState {
	int type, rate;
	Ps *ps;
	Dl dl;
	Rv *rv;
	Bq bq[5][4];      /* EQs: [band][stage] */
	float key[24];    /* parameters the filters were made for */
	float env;        /* limiter */
	int silent;
};

int fx_supported(int type)
{
	switch (type) {
	case FX_ECHO: case FX_FLANGE: case FX_DISTORTION: case FX_LIMITER: case FX_PITCHSHIFT: case FX_CHORUS:
	case FX_SFXREVERB: case FX_THREE_EQ: case FX_MULTIBAND_EQ:
		return 1;
	}
	return 0;
}

static float par(const float *p, int np, int i, float def) { return i < np ? p[i] : def; }

FxState *fx_new(int type, const float *params, int np, int rate)
{
	if (!fx_supported(type))
		return NULL;
	FxState *f = calloc(1, sizeof *f);
	if (!f)
		return NULL;
	f->type = type;
	f->rate = rate;
	f->env = 1;
	f->key[0] = -12345;
	int ok = 1;
	switch (type) {
	case FX_PITCHSHIFT:
		f->ps = ps_new((int)par(params, np, 1, 1024));
		ok = f->ps != NULL;
		break;
	case FX_ECHO:
		ok = dl_init(&f->dl, (int)(clampf(par(params, np, 0, 500), 1, 5000) * 0.001f * (float)rate) + 1);
		break;
	case FX_FLANGE:
		ok = dl_init(&f->dl, (int)(0.022f * (float)rate) + 4);
		break;
	case FX_CHORUS:
		ok = dl_init(&f->dl, (int)(0.102f * (float)rate) + 4);   /* depth 100 = 100 ms */
		break;
	case FX_SFXREVERB:
		f->rv = rv_new(params, np, rate);
		ok = f->rv != NULL;
		break;
	}
	if (!ok) {
		fx_free(f);
		return NULL;
	}
	return f;
}

void fx_free(FxState *f)
{
	if (!f)
		return;
	if (f->ps)
		ps_free(f->ps);
	if (f->rv)
		rv_free(f->rv);
	free(f->dl.line[0]);
	free(f->dl.line[1]);
	free(f);
}

static int key_changed(FxState *f, const float *p, int np)
{
	if (np > 24)
		np = 24;
	if (f->key[0] != -12345 && memcmp(f->key, p, sizeof(float) * (size_t)np) == 0)
		return 0;
	memcpy(f->key, p, sizeof(float) * (size_t)np);
	return 1;
}

/* Linkwitz-Riley crossover stages for the three-band EQ: slope 0 = 12 dB/oct, 1 = 24, 2 = 48 */
static int lr_stages(int slope, float *qs)
{
	if (slope <= 0) {
		qs[0] = 0.5f;
		return 1;
	}
	if (slope == 1) {
		qs[0] = qs[1] = 0.70710678f;
		return 2;
	}
	qs[0] = qs[2] = 0.54119610f;
	qs[1] = qs[3] = 1.30656296f;
	return 4;
}

static int tail_check(FxState *f, int silent_in, int n, int tail)
{
	if (silent_in)
		f->silent += n;
	else
		f->silent = 0;
	return f->silent < tail;
}

int fx_process(FxState *f, const float *p, int np, float *L, float *R, int n, int chans, int silent_in)
{
	float *ch[2] = { L, R };
	switch (f->type) {
	case FX_PITCHSHIFT: {
		/* ratio 0.5 .. 2 */
		float pitch = clampf(par(p, np, 0, 1), 0.5f, 2.0f);
		if (silent_in && f->silent > f->ps->n * 2)
			return 0;
		for (int c = 0; c < chans; c++)
			ps_run(f->ps, pitch, ch[c], n, c);
		return tail_check(f, silent_in, n, f->ps->n * 2);
	}
	case FX_ECHO: {
		/* delay ms, feedback %, dry dB, wet dB */
		int d = (int)(clampf(par(p, np, 0, 500), 1, 5000) * 0.001f * (float)f->rate);
		if (d > f->dl.len - 1)
			d = f->dl.len - 1;
		float fb = clampf(par(p, np, 1, 50), 0, 100) * 0.01f, dry = dbl(par(p, np, 2, 0)), wet = dbl(par(p, np, 3, 0));
		float peak = 0;
		for (int i = 0; i < n; i++) {
			int rp = f->dl.pos - d;
			if (rp < 0)
				rp += f->dl.len;
			for (int c = 0; c < chans; c++) {
				float x = ch[c][i], e = f->dl.line[c][rp];
				float w = x + e * fb;
				if (fabsf(w) < 1e-20f)
					w = 0;
				f->dl.line[c][f->dl.pos] = w;
				ch[c][i] = x * dry + e * wet;
				if (fabsf(e) > peak)
					peak = fabsf(e);
			}
			if (++f->dl.pos >= f->dl.len)
				f->dl.pos = 0;
		}
		return !silent_in || peak > 1e-5f;
	}
	case FX_FLANGE: {
		/* mix %, depth, rate Hz. Measured on FMOD's own flanger: dry 1 - mix, wet mix, one tap whose
		 * delay sweeps 0 .. depth^2 * 20 ms as (1 - cos) / 2, starting at 0 */
		float mix = clampf(par(p, np, 0, 50), 0, 100) * 0.01f, depth = clampf(par(p, np, 1, 1), 0.01f, 1);
		float rate = clampf(par(p, np, 2, 0.1f), 0, 20), inc = TWO_PI_F * rate / (float)f->rate;
		float span = depth * depth * 0.020f * (float)f->rate * 0.5f;
		for (int i = 0; i < n; i++) {
			float dly = span * (1.0f - cosf(f->dl.phase));
			f->dl.phase += inc;
			if (f->dl.phase > TWO_PI_F)
				f->dl.phase -= TWO_PI_F;
			for (int c = 0; c < chans; c++) {
				float x = ch[c][i];
				f->dl.line[c][f->dl.pos] = x;
				ch[c][i] = x * (1 - mix) + dl_read(&f->dl, c, dly) * mix;
			}
			if (++f->dl.pos >= f->dl.len)
				f->dl.pos = 0;
		}
		return tail_check(f, silent_in, n, f->dl.len);
	}
	case FX_CHORUS: {
		/* mix %, rate Hz, depth. Measured on FMOD's own chorus: one tap whose delay sweeps
		 * 0 .. depth^2 / 100 ms as (1 - cos) / 2 from 0; dry gain 1 / (1 + mix/200), wet the same
		 * times min(mix/50, 1) in the first channel; the second channel's copy runs a quarter cycle
		 * ahead and fades in from mix 50 to 75 */
		float m = clampf(par(p, np, 0, 50), 0, 100), rate = clampf(par(p, np, 1, 0.8f), 0, 20);
		float depth = clampf(par(p, np, 2, 3), 0, 100), inc = TWO_PI_F * rate / (float)f->rate;
		float span = depth * depth * 0.01f * 0.001f * (float)f->rate * 0.5f;
		float dry = 1.0f / (1.0f + m / 200.0f), wet = dry * (m < 50 ? m / 50.0f : 1.0f);
		float wet1 = dry * clampf((m - 50.0f) / 25.0f, 0, 1);
		if (2 * span > (float)f->dl.len - 2)
			span = ((float)f->dl.len - 2) * 0.5f;
		for (int i = 0; i < n; i++) {
			float dly = span * (1.0f - cosf(f->dl.phase));
			f->dl.line[0][f->dl.pos] = ch[0][i];
			ch[0][i] = ch[0][i] * dry + dl_read(&f->dl, 0, dly) * wet;
			if (chans > 1) {
				f->dl.line[1][f->dl.pos] = ch[1][i];
				ch[1][i] = ch[1][i] * dry + (wet1 > 0 ? dl_read(&f->dl, 1, span * (1.0f + sinf(f->dl.phase))) * wet1 : 0);
			}
			f->dl.phase += inc;
			if (f->dl.phase > TWO_PI_F)
				f->dl.phase -= TWO_PI_F;
			if (++f->dl.pos >= f->dl.len)
				f->dl.pos = 0;
		}
		return tail_check(f, silent_in, n, f->dl.len);
	}
	case FX_DISTORTION: {
		float lvl = clampf(par(p, np, 0, 0.5f), 0, 0.999f), k = 2 * lvl / (1 - lvl);
		for (int c = 0; c < chans; c++)
			for (int i = 0; i < n; i++) {
				float x = ch[c][i];
				ch[c][i] = (1 + k) * x / (1 + k * fabsf(x));
			}
		return 0;
	}
	case FX_LIMITER: {
		/* release ms, ceiling dB, maximizer gain dB, mode */
		float rel = 1.0f - expf(-1.0f / (clampf(par(p, np, 0, 10), 1, 1000) * 0.001f * (float)f->rate));
		float ceil = dbl(clampf(par(p, np, 1, 0), -12, 0)), gain = dbl(clampf(par(p, np, 2, 0), 0, 12));
		float env = f->env;
		for (int i = 0; i < n; i++) {
			float pk = 0;
			for (int c = 0; c < chans; c++) {
				ch[c][i] *= gain;
				if (fabsf(ch[c][i]) > pk)
					pk = fabsf(ch[c][i]);
			}
			float want = pk > ceil ? ceil / pk : 1.0f;
			env = want < env ? want : env + (want - env) * rel;
			for (int c = 0; c < chans; c++)
				ch[c][i] *= env;
		}
		f->env = env;
		return 0;
	}
	case FX_THREE_EQ: {
		/* low dB, mid dB, high dB, low crossover Hz, high crossover Hz, slope */
		float qs[4];
		int ns = lr_stages((int)par(p, np, 5, 1), qs);
		if (key_changed(f, p, np)) {
			float f1 = par(p, np, 3, 400), f2 = par(p, np, 4, 4000);
			for (int s = 0; s < ns; s++) {
				bq_set(&f->bq[0][s], BQ_LP, f1, qs[s], 0, f->rate);
				bq_set(&f->bq[1][s], BQ_HP, f1, qs[s], 0, f->rate);
				bq_set(&f->bq[2][s], BQ_LP, f2, qs[s], 0, f->rate);
				bq_set(&f->bq[3][s], BQ_HP, f2, qs[s], 0, f->rate);
			}
		}
		float gl = dbl(par(p, np, 0, 0)), gm = dbl(par(p, np, 1, 0)), gh = dbl(par(p, np, 2, 0));
		float lo[256], mid[256], hi[256];
		for (int c = 0; c < chans; c++)
			for (int i0 = 0; i0 < n; i0 += 256) {
				int m = n - i0 < 256 ? n - i0 : 256;
				float *x = ch[c] + i0;
				memcpy(lo, x, sizeof(float) * (size_t)m);
				memcpy(hi, x, sizeof(float) * (size_t)m);
				for (int s = 0; s < ns; s++) {
					bq_run(&f->bq[0][s], c, lo, lo, m);
					bq_run(&f->bq[1][s], c, hi, hi, m);
				}
				memcpy(mid, hi, sizeof(float) * (size_t)m);
				for (int s = 0; s < ns; s++) {
					bq_run(&f->bq[2][s], c, mid, mid, m);
					bq_run(&f->bq[3][s], c, hi, hi, m);
				}
				for (int i = 0; i < m; i++)
					x[i] = lo[i] * gl + mid[i] * gm + hi[i] * gh;
			}
		return tail_check(f, silent_in, n, f->rate / 20);
	}
	case FX_MULTIBAND_EQ: {
		/* five bands of (type, frequency, Q, gain) */
		static const int stages[15] = { 0, 1, 2, 4, 1, 2, 4, 1, 1, 1, 1, 1, 1, 1, 1 };
		static const int kinds[15] = { 0, BQ_LP, BQ_LP, BQ_LP, BQ_HP, BQ_HP, BQ_HP, BQ_LSHELF, BQ_HSHELF, BQ_PEAK,
		                               BQ_BP, BQ_NOTCH, BQ_AP, BQ_LP1, BQ_HP1 };
		if (key_changed(f, p, np))
			for (int b = 0; b < 5 && b * 4 + 3 < np; b++) {
				int t = (int)p[b * 4];
				if (t <= 0 || t >= 15)
					continue;
				for (int s = 0; s < stages[t]; s++)
					bq_set(&f->bq[b][s], kinds[t], p[b * 4 + 1], p[b * 4 + 2], p[b * 4 + 3], f->rate);
			}
		for (int b = 0; b < 5 && b * 4 + 3 < np; b++) {
			int t = (int)p[b * 4];
			if (t <= 0 || t >= 15)
				continue;
			for (int c = 0; c < chans; c++)
				for (int s = 0; s < stages[t]; s++)
					bq_run(&f->bq[b][s], c, ch[c], ch[c], n);
		}
		return tail_check(f, silent_in, n, f->rate / 20);
	}
	case FX_SFXREVERB:
		return rv_run(f->rv, p, np, L, R, n, chans, f->rate, silent_in);
	}
	return 0;
}
