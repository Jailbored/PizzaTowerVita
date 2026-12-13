/* DSP effects of the game's FMOD banks (FMOD_DSP_TYPE numbers), each running on one bus of one
 * event instance. Parameters come in FMOD's order every block (they can be automated).
 * Measured against the game's own fmodstudio.dll where noted in audio_fx.c. */
#ifndef AUDIO_FX_H
#define AUDIO_FX_H

enum {
	FX_ECHO = 6, FX_FLANGE = 8, FX_DISTORTION = 9, FX_LIMITER = 11, FX_PITCHSHIFT = 13, FX_CHORUS = 14,
	FX_SFXREVERB = 19, FX_PAN = 27, FX_THREE_EQ = 28, FX_MULTIBAND_EQ = 36
};

typedef struct FxState FxState;

/* 1 for the effect types run here (pan is the spatializer, done by the mixer) */
int fx_supported(int type);
/* params: the effect's starting parameters (sizes delay lines) */
FxState *fx_new(int type, const float *params, int np, int rate);
void fx_free(FxState *f);
/* n frames of L (and R when chans == 2) in place. Returns 1 while the effect still has sound
 * of its own to give out (echo and reverb tails, pitch shifter latency) after silent input. */
int fx_process(FxState *f, const float *params, int np, float *L, float *R, int n, int chans, int input_silent);

#endif
