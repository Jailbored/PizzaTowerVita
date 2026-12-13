# FMOD Studio banks (Pizza Tower, FMOD 2.02, bank format 0x8e/0x8c)

Working notes from reverse engineering the game's `sound/Desktop/*.bank` files.
Nothing here contains game data; offsets are byte offsets into chunk bodies.

## Files
- `Master.bank` (buses, global parameters), `Master.strings.bank` (path table, compressed `STDT`),
  `sfx.bank` (466 events, 544 sounds), `music.bank` (155 events, 143 sounds).
- 621 events in all. Paths and GUIDs are easiest to get from fmodstudio.dll on the PC
  (`Bank_GetEventList`, `EventDescription_GetPath/GetID/GetParameterDescription*`).
- Global parameters: musicVolume, sfxVolume, masterVolume, swapmode, isnoise, musicmuffle,
  clones, pillarfade, focus (0-1), totem (0-2). Event parameter `state` (0-20) drives music.

## RIFF layout
`RIFF FEV ` > `FMT ` (u32 0x8e, u32 0x8c) > `LIST PROJ` > object lists
(`EVTS/EVNT`, `TLNS/TMLN`, `WAIS/WAIT`, `MUIS/MUIT`, `PRMS/PARM`, `PMLS/PMLO`, `GBSS/GBUS`,
`MBSS/MBUS`, `IBSS/IBUS`, `RBSS/RBUS`, `BEFX/BEFF`, `CTRS/CTRL`, `CRVS/CURV`, `MODS/MODU`,
`WAVS/WAV`, ...) plus `SNDH` and `SND ` (the FSB5).
Each object is `LIST:XXXX` whose first body chunk starts with the object's own GUID (16 bytes).
Objects refer to each other by GUID, also across banks (events in sfx.bank use PARMs from
Master.bank).

## Sound data
- `SNDH` (12): u32 ?, u32 offset of SND data in the file, u32 size.
- `SND ` body: 8 zero bytes, then an FSB5 (version 1, mode 15 = Vorbis), all 44.1 kHz.
- `WAV ` (30 bytes, one per FSB subsound): GUID(16), u16 12, u32 0, u16 subsound index (+22), ...
  A waveform instrument's WAIB has (instrument GUID, waveform GUID); the waveform GUID is a WAV.
- FSB5 subsound header: u64 bits: next-chunk 1, freq code 4, stereo 1, data offset 28 (x16),
  frames 30. Extra chunks: 11 = Vorbis data (u32 setup CRC32, then seek table), 13 = ?,
  3/4/5 = loop points / other.
- Vorbis packets: u16 length + packet bytes, back to back. Block sizes 256/2048.
- Setup headers: not stored in the bank. Two are used (stereo 0xc4c30a29, 3832 bytes;
  mono 0x355295ca, 3189 bytes); CRC32 of the full `\x05vorbis...` setup packet = the id.
  fmod.dll keeps them in a split form (not decoded). Taken from vgmstream's table
  (read from the exe as data; checked by CRC). stb_vorbis decodes them sample-exact vs FMOD.
- To use stb_vorbis: wrap as Ogg (id header with bs 8/11, comment, setup, one packet per
  page) with real granule positions (stb rejects -1 granules; >= 2^50 is an error).

## Timeline units
Positions/lengths are u32 samples at 48 kHz (event length in ms = units / 48).

## Array encoding (used everywhere inside bodies)
u16 v: count = v >> 1. If v & 1: fixed-size elements, and when count > 0 a u16 element size
follows, then the elements. If not v & 1: variable-size elements, each with a u16 size prefix
(the size counts the bytes after the prefix). `0100` = empty fixed array, `0000` = empty
variable array.

## Timelines (TLNB)
guid, empty fixed array, instruments (fixed, 24 bytes: instrument GUID, u32 start, u32 length),
variable array (empty here, tempo markers?), markers+regions (variable: GUID, u32 pos,
u16 name length, name, u32 length; length 0 = marker), fixed array (empty).
Unnamed regions are loop regions; their behaviour is a TRAN that jumps back.

## Transitions (LIST:TRAN = TRNB + TRTL)
TRNB: guid, destination GUID (marker or region; jump to its position/start), u32 a, u32 b
(trigger window; a == b = transition marker, loop regions use a == b == region end),
u32 condition bytes, conditions (u32 0x11, PARM GUID, u32 0x5020, f32 min, f32 max),
u32 0, u32 0, f32 probability (100), u32 flags (2 = loop region, 0/1/4 for others).
TRTL (transition timeline, may be empty): u32 length (48 kHz units), 3 empty arrays,
u32 fade lengths x2, then fixed arrays of (bus GUID, curve GUID) for fade-in and fade-out.

## Buses
`BUS `: u32, u32, fixed array, effect array (BEFF GUIDs), u16 8, f32 volume dB, ...
Each event has its own MBUS (master), IBUS (input), GBUS per track. Master.bank has 3 GBUS,
1 MBUS, 1 RBUS (mixer).

## Automation
- PROP chunk (in an object's LIST:PRPS): u32 property id (0 = volume, 1 = pitch?,
  1000+n = effect parameter n), u32 type, MAP GUID (fader mapping), then CTRL GUIDs.
- PMLO (parameter layout): PMLB (guid, PARM GUID, flags), CTRO = fixed array of CTRL GUIDs
  driven by that parameter.
- CTRL (plain chunk, 52): CTRL GUID, target object GUID, CURV GUID (== CTRL GUID), u32.
- CURV (plain chunk): guid, CTRL GUID, u16 type (5/7), u16 16, points (f32 x, f32 y, f32 shape,
  f32 ?). Volume curves are in fader units, mapped through MAP.
- MAP (plain chunk in MPGS): guid, u16 19, u16 8, pairs (fader value, dB):
  (-42,-80) (-39,-60) (-36,-50) (-32,-40) (-27,-30) (-20,-20) (-10,-10) (0,0) (10,10).

## Effects (LIST:BEFF = BEFB + PMEF)
BEFB: guid, u32 FMOD_DSP_TYPE, u8. Seen: 6 echo, 8 flange, 9 distortion, 11 limiter,
13 pitch shift (57), 14 chorus, 19 SFX reverb, 27 pan = spatializer (one shared preset used by
332 3D events), 28 three-EQ, 36 multiband EQ (music muffle, automated by parameters).
PMEF: u32 parameter count, then the DSP parameters in FMOD's order (encoding to finish).

## Modulators (MODB, 50)
guid, u16 ?, target GUID (instrument or effect), u32 property (1000+n = effect parameter n),
u32 kind (1 = random?), f32 0, f32 amount.

## Events
All events have max instances INT_MAX. EVTB: guid, 16 zero bytes, TMLN, IBUS, MBUS, i32 max
instances, ..., PMLO array (one per parameter), ..., GBUS GUIDs.

## Objects seen so far
- `EVTB`: guid, 16 zero bytes, TMLN guid, IBUS guid, MBUS guid, ..., PMLO guids
  (one per parameter), ..., GBUS guids.
- `TLNB`: guid, u16 1, u16 n?, u16 0x18, then instrument placements
  (instrument GUID, u32 start, u32 length), then markers / loop regions
  (GUID, u32 pos, u16 name length, name). `LIST:TRNS` holds `LIST:TRAN` transitions:
  `TRNB` (guid, destination marker GUID, u32 positions, PARM condition with min/max floats)
  and `TRTL` (transition timeline: fades).
- `WAIB`: instrument GUID, WAV GUID. `MUIB`: guid. `PLST`: u32 2?, u32 1?, u16 count*? ,
  then (instrument GUID, float weight) entries.
- `INST` (130 bytes, shared by all instrument types): +0 owner timeline GUID (zero inside a
  multi instrument), +16 float volume dB, +20 float pitch (semitones?), +72 const 1.0,
  +80 INT_MAX, +84 u16 0x18, +86 output GBUS GUID, ... (rest to decode).
- `PRMB`: guid, u32 flags (1 = global?), u32, u16 name length, name, floats min/max/default.
- `GBSB`/`MBSB`/`IBSB`: guid, u16 0x18, parent bus GUID. `BUS `: volume dB as float
  (e.g. -12 = 0xc1400000), effect GUIDs (`BEFF`).

## Confirmed details (audio round 1, checked against the game's fmodstudio.dll)
- All sounds are 48 kHz (FSB rate code 9), Vorbis, 1 or 2 channels. Raw packets are decoded by
  stb_vorbis driven packet by packet (runtime/src/audio_vorbis.c); output equals FMOD's to
  float rounding, from the start and from any seek point (seek = granule after packet p, offset
  of p: packet p only primes the decoder).
- Timeline positions and lengths are 48 kHz frames. INST +114 u32 = start offset into the sound
  (frames); INST +24 i32 = loop count (-1 forever, 0 once). Instruments are cut at the end of
  their region; a playhead that jumps into a region plays the sound from the matching point.
- Transitions (TRNB flags): 0/1 transition marker at `a`; 2 loop region, jump to `dest` (the
  region start) on reaching `a` (region end); 4 transition region [a, b), jump while inside if
  the condition holds. Condition tokens: 0x11 + PARM GUID + range; 0x1002 AND, 0x1102 OR.
- PROP: u32 id (0 volume, 1 pitch, 4 instrument fade, 1000+n effect parameter n), u32 type, MAP
  GUID, CTRL array. Automation curve y goes through the MAP (fader scale for volume:
  -42 -> -80 dB ... 0 -> 0 dB). Several curves on one volume add in dB. An automated property
  ignores its base value. Timeline curves (CTRO of a timeline) have u32 frame positions as x.
- Modulators name their target object; random (kind 1) on instrument pitch or effect parameter;
  AHDSR (kind 0) on event master volume: values[2] attack ms, values[5] release ms (hold/decay go
  to a 0 dB sustain). FMOD fades along its fader scale: measured release curve in audio.c.
- PMEF: u32 count, then per parameter u32 type (0 f32, 1 i32, 2 u8 bool, 3 u16 len + data),
  then 1 trailing byte. Pan effect (27) parameters 11-16: rolloff (0 linear squared), min, max,
  extent mode, sound size, min extent.
- 3D panning (the shared spatializer, 353 events): FMOD's stereo mix depends only on the
  left/right offset (|dx|), the rolloff on the full distance ((1 - (d-1)/1399)^2). Gains were
  measured with the game's own DLL and tabulated in runtime/src/audio_pan.h (stereo sources
  feed both outputs; mono sources get about +0.7 dB at the centre).
- The music bus' multiband EQ (musicmuffle) is flat at muffle 0 (low pass 22 kHz, high pass
  20 Hz), matching the measured response; effects are not applied yet.
- Transitions with b > a are regions whatever their flags (0 and 4 seen): while the playhead is
  inside and the condition holds, jump. Flag 4 (music section switches) is relative: destination
  + (pos - a), wrapped to the length of the marker region at the destination (measured; FMOD's own
  landing point varies by up to ~75 ms because it seeks streams coarsely). Flag 0 regions drive the
  sfx state machines (mach 1-4, superjump release). b == a: a point that fires when crossed.
  The crossfade shape of a faded section switch (medieval, 5 s) is not yet checked.

## Effects (measured against the game's fmod.dll, 2026-12-09)

Implemented in runtime/src/audio_fx.c; the per-event graph (buses between instruments and the
event's master bus, deepest first, effects before the panner on the bus's own channels, effects
after it on the panned stereo) is in audio.c (build_graphs, inst_process).

- Bypass: the byte after the type in BEFB is 1 for effects switched off in the project (33 of
  them: every fakepep echo/flange, two 3-band EQs, the bellcollect limiter). FMOD plays those
  events dry. sndconv.py stores it as type | 0x10000.
- Mono in a 2D event (no panner) is centre-panned, 3 dB down on each side. Mono into a stereo bus
  inside an effect graph: the same.
- Echo [delay ms, feedback %, dry dB, wet dB]: plain delay line; matches sample for sample.
- Flange [mix %, depth, rate Hz]: dry 1 - mix, wet mix, one tap sweeping 0 .. depth^2 * 20 ms as
  (1 - cos)/2 from 0. Exact.
- Chorus [mix %, rate Hz, depth]: one tap per channel sweeping 0 .. depth^2/100 ms as (1 - cos)/2;
  dry gain 1/(1 + mix/200); first channel's wet = dry gain * min(mix/50, 1); second channel's copy
  is a quarter cycle ahead and fades in from mix 50 to 75. Exact at moderate rates (0.91
  correlation at machroll's 7.5 Hz / 100).
- Pitch shift [pitch ratio, fft size, overlap, max channels]: Bernsee smbPitchShift, except the
  shifted bin index is rounded, not truncated (that matches FMOD's levels on tones and noise;
  0.99 correlation). Random modulator on the pitch: 24 semitone range, st = (rnd - 0.5) *
  amount * 0.24. Instrument pitch random: 48 semitone range (* 0.48).
- 3-band EQ: Linkwitz-Riley crossovers (slope 0/1/2 = 12/24/48 dB); 0.99 / 0.95 correlation.
- Multiband EQ: RBJ biquads; types 1 and 4 (the only ones the game uses) exact; the cascaded
  24/48 dB types differ by up to 2 dB (not used).
- Distortion: y = (1+k)x / (1+k|x|), k = 2 level / (1 - level). Exact.
- Limiter: instant attack, release ms; exact.
- SFX reverb: inputs summed (L + R); early part = dense taps from the early delay to ~140 ms with
  about the input's energy, unfiltered; late part starts at early + late delay with a burst, then
  decays at the set time, through a gentle high cut; its level barely depends on decay time.
  Early/late mix: each part 0, -0.5, -3, -10, off dB at 0/25/50/75/100 (mirrored). Ours is a
  20-tap early section + 8-tap late onset + 4-line FDN, within ~1 dB of FMOD's energy per time
  region (not sample-exact).
- Cost on the PC (Vita about 10x): pitch shift 3 ms per second of mono sound after
  optimisation (FFT 1024, 4x overlap), 3-band EQ 3 ms stereo, reverb 2.5 ms, the rest under 1 ms.
  One decoded voice is about 3.6 ms.

### Detune-only pitch shifters (2026-12-09, console_snd3.log)
46 of the 57 active pitch shifters sit at pitch 1 with only a random modulator (collect, step,
punch, the voices...). Running an FFT shifter for each made Ancient Cheese take 57-97% of the
sound core (a row of collects = a dozen vocoders). They now play as a change of the voices' rate
(audio.c EvDetune / inst_detune; PT_SOUND_VOCODER=1 forces the FFT path for tests). FMOD's FFT
shifter changes the level depending on the sound (+3.5 dB on tonal effects, ~0 on speech, +8.5 on
bellcollect with its second shifter), so the level difference against FMOD over 24 random plays
per event is measured (scratchpad detfmod.py -> out/detune_gain.json, local only) and sndconv.py
stores it as the DGAN table (event index, dB). Result within 0.8 dB of FMOD.
Also fixed: the effect graph read node buffers at a different offset than voices wrote them when
a block was split by a timeline marker.

### Round 5 (2026-12-10, console_snd4.log)
- Pitch shifter: the one-sided inverse halved the DC and Nyquist bins (the hermitian inverse
  has them once). bellcollect's sample is mostly 13-29 Hz sub-bass, so it lost ~5 dB vs FMOD.
  Fixed (audio_fx.c, re[0]/re[h] doubled). Below ~60 Hz FMOD still differs by 1-2 dB in no clear
  rule; inaudible.
- The detune gain table (DGAN) is now measured on the audible band (FFT high-pass at 150 Hz,
  PT_SOUND_NODGAN for the measurement): total energy had made bellcollect +8.5 dB (sub-bass),
  the audible bell needed +2.6. All checked events match FMOD to 0.0 dB.
- Collision events: a child's collision event with an object replaces the parent's
  (instance.c). obj_escapecollect (the red clocks) waits for Pizza Time, its parent
  obj_collect does not; both ran, so clocks were collected early.
- Mixer: lets waiting game calls take the lock between events (g.api_waiting), and keeps short
  resident sounds decoded (PCM cache, 6 MB, LRU; first play keeps its frames, cut-short plays
  resume). The [sound] log has a second line: decoding / events share and the costliest events.

### Round 6 (2026-12-10, console_snd5.log)
- Per-event costs on the console (new log line): bellcollect up to 54% of a core, kashingcombo
  33%, comboup (reverb) 10-20%, ratsniff (3-band EQ, one per rat) 11%. One FFT pitch shifter
  channel is ~10% of the Vita core, an EQ/reverb a few % per playing event.
- Baked effects (audio.c Bake): events whose effects never change (no automation; random only
  as pitch-shifter pitch, which becomes the voice's rate; no limiter/distortion; none after the
  panner; short resident non-looping sounds) get each sound run through its bus effects once on
  the loader thread (offline tools: at once). Later plays skip the graph like effect-free
  sounds; the tail plays past the region's end (the voice detaches). Input is cut at the
  region's end (comboup's waves are longer than its region). 12 MB budget, never evicted.
  PT_SOUND_NOBAKE=1 runs effects live.
- Pitch shifter crunch: the inverse FFT read the imaginary parts of the DC and Nyquist bins; the
  DC bin's phase drifts when the pitch moves, so bellcollect (sub-bass heavy) got a loud 24 kHz
  tone (+45 dB over FMOD in 12.8-24 kHz). Zeroed. bellcollect's DGAN re-measured: +3.7 dB.

### Round 7 (2026-12-10, console_snd6.log)
- FMOD drops the first mix block of sounds whose buses have effects: the event's DSP graph is made
  on one block and its sounds start on the next, at the position they would have reached (kept
  in time). Measured with the game's fmodstudio.dll (NRT): effect events lose exactly one block
  at 256/512/1024 buffers, plain events nothing. The game sets no buffer size: FMOD's default
  1024 frames. bellcollect's click is in that block; ours played it and the FFT shifter made it
  the "sharp" part. Now: Voice.mute (FMOD_START_DROP 1024) for sounds starting with an event that
  has any non-pan effect (ev_drop), and bakes zero their input up to s0 + 1024.
- fmodrender.py: FM_BLOCK (default now 1024, the game's) and FM_BYPASS (DSP types bypassed
  before the first mix: hears FMOD's decode without its effects).
- DGAN re-measured against FMOD at 1024 with the drop: bellcollect 3.71 -> 7.14 dB (the click had
  made up for a body 7 dB too quiet), ratdead, doiserock, punch, uppercut also moved. Clock events
  now equal FMOD's level over 24 plays. Open: comboup 4 dB under FMOD (before this round too),
  ratdead ~2.6 dB under.
- Bakes: all sounds of bakeable events are queued at startup (FFT pitch shifters and reverbs
  first) and made on the loader thread, which sleeps 1 ms every 3 ms of work (the page loader
  shares its core and priority). 78 of 79 sounds, 24 MB (budget 24 MB, MAX_BAKES 1024); done
  before the intro ends in Vita3K. Log: "baked N of M sounds".

### Round 8 (2026-12-10, console_snd7.log)
- The console's crunchy/sharp/loud pitch-shifted sounds were a Vita build bug: audio_fx.c built
  with -ffast-math by GCC for ARM made the FFT pitch shifter put out noise as loud as the sound
  (x86 with the same flags is fine). Found with the bake dump: a file "bakedump" in the data
  folder (PT_SOUND_BAKEDUMP=dir on PC) writes every bake as raw int16
  (bake_EV_WAVE_S0_CH.raw); Vita3K's bakes vs the PC's showed only the real pitch shifts broken
  (bellcollect, kashingcombo, myea, sliders), every EQ/reverb/echo and the decoder exact.
  audio_fx.c is now -O3 without fast math: all 78 Vita bakes match the PC (worst -48.6 dB).
- Real-time FMOD (fmodrt.py: WAV writer in real time, default 1024x4 buffer, studio updated at
  60 Hz) gives bellcollect the same level as NRT FMOD and ours (17.2 / 17.2 / 17.3 dB per play).
- Slowdowns in console_snd7: lock waits now ~0.2 ms/frame (worst 100 ms per 5 s, was 306); the
  slow frames are the game's own frame work (15-20 ms in ruin_10..12). Earlier no-sound logs
  (console_prof14-18) had 13-17 ms in those rooms; a like-for-like check needs the same route
  with and without a "nosound" file.

### Perf round (2026-12-10, console_prof19.log, profiled)
- Console is a uniform ~20x slower than PC per function (444 MHz, clocks already max); no
  Vita-only hot spot. Console profile windows carry ~4 ms/frame of profiler overhead (clock read
  0.7 us, ~2900 timed calls/frame); unprofiled ruin_5 runs 13.7 ms/frame.
- PC sampler (headless, PT_SAMPLE=frame; now also PT_SAMPLE_CALLERS=name or @caller for two
  caller frames via x64 unwind) on ruin_11 Pizza Time found: C library llround ~5% (runtime
  rv_to_int of reals; now inline gm_llround, as compiled code already did); keyboard events
  walked all 470 instances with hash lookups per held key every frame though no object has
  them (event_anyone() skips events no object defines, also draw sub-events). PC A/B: 0.554 ->
  0.532 ms/frame (-4%); traces identical in 24 rooms (abtrace.sh).
- The input library (tdp_input key/action updates) is ~9% of a frame everywhere (struct field
  hash lookups and method calls in compiled code); left as is (native rewrite = game logic).
- Fixed: with sound off (PT_NO_SOUND, Vita "nosound" file, headless runner) the sound API took
  a lock that audio_init never made -> crash. Every locking API call now returns when !g.ok.
  Headless runner has a crash reporter (stack from the PDB) via sampler_crash_handler().

### Perf round 2 (2026-12-11, console_perf1.log)
- Console with round 1 (llround, event skips): about the same as before within route noise
  (ruin_11 16.5 -> 14.8 ms mean work, ruin_12 one worse window).
- Per-event instance lists (instance.c event_list/event_view, PT_NO_EVLISTS=1 to compare): per
  ev_slot, the "all" list filtered by the object's event mask, kept up to date on create/destroy
  like the object lists, rebuilt on g_inst_gen. event_for_all and build_list (draw sub-events)
  use it. Valid because object_index never changes after creation and object events are fixed.
- PC headless (no profiler; ab2.sh, "ran N frames ... ms/frame"): ruin_11 0.395 -> 0.355 ms
  (-10% with round 1), ruin_5 0.410 -> 0.382, entrance_7 0.379 -> 0.354. Lists alone ~5%.
  Traces identical in 23 of 24 rooms; tower_1's "secret eye" debug numbers vary run to run
  even with the old build.
- Tried a lean compiled->compiled call path (skip call_args/vm_run_code/run_inner): no
  measurable PC gain, reverted. Note: PT_PROFILE timings can't see changes that the profiler's
  run() hook bypasses; use the headless total time.

### Perf round 3 (2026-12-11, console_perf2.log)
- Per-event lists: no visible console change either (room means within route noise, ~400
  frames > 20 ms in the ruin rooms as before). PC hot spots (instance walks, cache misses) are
  not the console's. Means are mostly under 16.7 ms; the dips are single 25-50 ms frames
  (texture page uploads up to ~3 ms each, sound lock waits up to 100 ms per 5 s).
- New sampling profiler (prof.c sampling mode + prof_thread.c; "profsample" file on the Vita,
  PT_PROFILE_SAMPLE=1 on PC): game thread only stores its script/builtin stack, stage, zone, GL
  and present flags; a thread on core 1 samples every ~200 us. PC overhead not measurable
  (0.36 vs 0.355 ms/frame). Same report format, plus present time.

### Perf round 4 (2026-12-11, console_samp2.log: first console sampled profile)
- Ruin rooms, 27 windows: frame 17.1 ms, present 3.0 ms. step 7.1 (scripts 4.8, builtins 2.2),
  draw 4.8 (scripts 1.3, builtins 1.6, GL 0.9, runtime 1.1), end step 1.1, collision 0.4.
  Top self: place_meeting 0.59, obj_player Step 0.59, tdp_input key/action 0.81 (input lib
  ~1.25 ms total), instance_place_list 0.39, scr_playersounds 0.25, texture_set_stage 0.21,
  gpu_set_blendenable 0.19 (both = the batch flush they cause), ds_list_clear 0.16,
  fmod stop/is_playing 0.19.
- Fixes: ds_list_clear clears in place (was free + 2 callocs); audio_stop returns without the
  lock for stopped/unknown handles, audio_is_playing reads without the lock.
- New sampled zones: "batch flush (CPU)" (gfx_flush, nested-safe) and "GL state calls"
  (blend / sampler GL work) to split the draw builtins next time.

### Perf round 5 (2026-12-11, console_samp3.log)
- Round 4 on console: step 7.09 -> 6.81 ms; ds_list_clear and fmod stop/is_playing gone from
  the top list. Frame 17.13 -> 17.04, fps median 59.4. New zone: batch flush CPU 0.80 ms/frame
  (GL draw itself 0.87 ms counted as GL), GL state calls 0.02.
- fmod_event_instance_set_3d_attributes rose to 0.14 ms (lock): now lock-free too.
- Profiler: slow-frame report (frames > 20 ms end to end, PT_SLOW_US to change): per stage /
  zone / present ms per slow frame vs the other frames, and the 15 functions with the most
  extra time in slow frames. Flush sub-zones "pending fills" and "GL setup".
- Note: gml_Script_scr_sleep is the game's own hit-pause busy wait (by design), it makes
  frames > 20 ms on PC too; don't count those as performance problems.

### Perf round 6 (2026-12-11, console_samp4.log: first slow-frame report)
- Ruin rooms: 479 of 8700 frames > 20 ms (5.5%), avg ~28 ms. Extra time per slow frame:
  "outside game_frame" +6.9 ms (normally 0.4), step +5.9 (collision builtins: instance_place_list
  +1.6, scr_solid_player +0.8, check_slope_player +0.6, instance_place +0.5, place_meeting +0.5),
  draw +0.8; present -2.5 (no vsync wait left). scr_sleep (game's hit-pause) only +0.5.
- Outside game_frame = log flushes: log_write opened, wrote and closed log.txt on the card on
  the game thread (every 2 s for [perf], room changes, buffer full). Now a 256 KB ring and a
  pt_log thread on core 1 (log_drain() before fatal / exit).
- instance_place_list: builtin_lookup("ds_list_add") (linear strcmp over all builtins) per call
  -> cached; collide_all_at's malloc/free per call -> static buffer. scr_solid_player calls
  instance_place_list twice and place_meeting up to 5 times per pixel moved.
- Round 5 on console: set_3d_attributes gone from the top list; flush "pending fills" 0.54 ms
  of the 0.82 ms flush CPU (clear quads on the Vita).

### Perf round 7 (2026-12-11, console_samp5.log)
- Round 6 on console: fps median 59.1 -> 59.9, p10 56.6 -> 57.1. Slow frames 5.5% -> 3.9%
  (avg 27.9 -> 24.5 ms). outside game_frame 0.40 -> 0.12, instance_place_list 0.41 -> 0.19,
  step 6.71 -> 6.27 ms.
- Slow frames now: step +6.1 (instance_place_list +0.77, scr_solid_player +0.73, place_meeting
  +0.65, check_slope_player +0.63, instance_place +0.45), outside +2.1, draw +1.9.
- Profiler: zones "collision calls (all)" (collide_at / collide_all_at) with "candidate
  search" and "shape tests" inside, "[perf] log lines"; memo hits/misses per frame.
  PC ruin_11: ~500 collision calls a frame, 83% memo hits.

### Perf round 8 (2026-12-11, console_samp6.log)
- fps p10 57.1 -> 57.6, median 59.9. Slow frames 4.0%, 23.7 ms avg.
- Collision calls 0.84 ms/frame: candidate search 0.27, shape tests 0.08, rest (memo lookup,
  own shape, queued-move processing) ~0.5. Memo on console: 91 hits, 70 misses a frame.
- Slow frames: "[perf] log lines" +2.04 ms per slow frame = ~10 ms per 2 s block. Cause
  suspected: audio_log_stats / audio_stats used mx_lock (waits for a whole mixed block)
  instead of api_lock (mixer yields between events). Switched; the block now logs its own
  timing ("[perf] this block: ... VRAM free, RAM free, sound stats").
- Zone " col: moved-instance updates" (col_geo_drain) added inside collision calls.

### Perf round 9 (2026-12-11, console_samp7.log)
- Sound stats now 0.3 ms (api_lock fix worked). The [perf] block still cost ~10 ms every 2 s:
  its own timing showed vglMemFree(VGL_MEM_VRAM) at 10-14 ms on the console in a level (heap
  walk). Now asked only at startup and on room-change frames; the [perf] line says
  "free VRAM at room start". (RAM free query is 0.07 ms, kept.)
- Collision: candidates 0.24, tests 0.08, moved-instance updates 0.22, rest ~0.38 ms/frame;
  memo 98 hits / 73 misses a frame. Slow frames 4.6% (400 of 8700), ~84 of them the VRAM query.

### Where it stands (2026-12-11, console_samp8.log)
- VRAM query fix worked ([perf] block 0.5 ms). Since the sampler started: fps p10 55.4 -> ~57,
  median 58.9 -> 59.9; slow frames 5.5% -> 4.2%. Further small fixes give little.
- vitaGL already triple-buffers (gxm_display_buffer_count 3), clocks already max
  (444/222/222/166). Dips are sustained windows whose average work is ~17 ms, not single spikes.
- Game thread in a level: step 6.6 (scripts 4.8) + draw 5.0 (scripts 1.3, builtins 0.9, GL 0.9,
  runtime 1.8) + end step 1.1 + rest ~0.8 = ~13.5 ms + present wait.
- Remaining big options: render thread (move GL submission + flush + layer drawing to another
  core, ~2.5 ms) or faster compiled GML (typed codegen, scripts ~7 ms).

## Render thread (2026-12-11)

GL moved to its own thread (runtime/src/gfx_mt.c): the gfx_* calls are recorded into a 4 MB ring and replayed by pt_render (core 1, priority 100) through gfx_gl.c, which is compiled with rgfx_* names (gfx_real.h). Texture ids are handed out by the recorder and mapped on the thread; shader creation, uniform lookups (cached), readbacks and the base sampler wait for the thread. gfx_present records the swap and waits only for the previous frame (one frame in flight). vglMemFree runs at the present (it walks heaps the GL thread changes). A `norenderthread` file turns it off; the GPU debug modes turn it off too. PC: PT_RENDER_THREAD=1.

Console (samp9 vs samp8): fps p10 57.4 -> 59.7, lowest 2 s window 50.1 -> 55.5, game-thread work 13.6 -> 11.6 ms, render thread busy ~2.7 ms per frame, slow frames 4.2% -> 3.2%. What is left in slow frames is game logic: scr_sleep (the game's own hit pause, by design) and per-pixel player collision.
