# Pizza Tower PC data: what the port has to read

All figures are from the Steam copy in `Pizza Tower/`. Tools that produced
them are in `tools/` and take the path to `data.win` as an argument.

## data.win

- GameMaker VM build, bytecode version 17, GMS 2022.9+ chunk layout
  (TXTR entries have width/height/index fields, TGIN has directory/extension/load type).
- Internal name `PizzaTower_GM2`, 960x540 window.
- 12,708 code entries, 22 MB of bytecode, 2,515 scripts.
- 555 distinct built-in functions are called (list: `out/builtins.txt`,
  sorted by call-site count). By prefix: layer 64, ds 48, draw 34,
  fmod 25, string 23, buffer 18, window 17, camera 16, sprite 16, audio 14,
  part 14, view 14, instance 13, surface 11.
- ROOM chunk is 57 MB.

| Chunk | Count |
|---|---|
| SPRT | 4,640 sprites, 13,920 frames, all normal (no Spine/SWF) |
| BGND | 147 tilesets |
| OBJT | 1,229 objects |
| TXTR | 287 pages, almost all 2048x2048 |
| TGIN | 36 texture groups |

### Textures

TXTR blobs are `2zoq`: magic, u16 width, u16 height, u32 decoded size,
then a bzip2 stream. Inside is GameMaker's QOI variant: `fioq`, u16 w, u16 h,
u32 data length, then the pre-1.0 QOI op set (INDEX, RUN_8, RUN_16, DIFF_8,
DIFF_16, DIFF_24, COLOR with per-channel flags), hash `(r^g^b^a) & 63`,
start pixel (0,0,0,255). The DIFF fields are two's-complement signed
(DIFF_8: three 2-bit fields; DIFF_16: 5/4/4 bits; DIFF_24: four 5-bit fields),
not biased like QOI 1.0. Reading them as biased gives horizontal smearing.
Decoder: `tools/qoi.c`, checked against UndertaleModTool's QoiConverter.

Some pages (e.g. 186) use bzip2's legacy *randomised* block flag, which needs
the 512-entry rNums table. `runtime/src/bzip2.c` supports it; all 287 pages decode
(`ptheadless --check-pages` compares them with reference dumps).

Texture page items (TPAG) are 11 u16 values: source x/y/w/h, target x/y/w/h,
bounding w/h, page. Sprite frames refer to them by file offset.

Texture groups follow the levels (e.g. `playergroup` 15 pages, `hubgroup` 31,
`bossgroup` 19, `Default` 38, one group per level of 2-25 pages), so the
resident set at any moment is Default + player + hud + baddie + the current
level's group, not all 287 pages.

### Texture budget (from `tools/analyze_textures.py`, results in `out/textures.json`)

- 4.4 GB as RGBA8. 247 of 287 pages have 256 colours or fewer (fully
  transparent pixels counted as one); median is 48 colours, 42 pages have 16 or fewer.
- Best lossless-ish choice per page: P4 for 42 pages, P8 for 205,
  DXT5 for the 40 that have more colours. Total about 950 MB, so it all fits
  on the memory card, but not in RAM.
- Cropping pages to their used area saves almost nothing: the pages are packed full.
- Loading whole texture groups is too coarse. Default + player + hud + baddie +
  level structure + small + background + noise alone is about 270 MB at
  those formats, before the level's own group (hub 118 MB, boss 75 MB,
  freezer 74 MB). The Vita leaves roughly 300 MB of main RAM plus about 110 MB
  of CDRAM to homebrew.
- Conclusion: the port has to stream **per sprite**, not per page. The converter
  should repack frames into small per-sprite atlases. The runtime loads a sprite
  on first use (prefetching the sprites a room's objects reference when the
  room starts) and evicts least-recently-used sprites under a fixed budget.

### Runner version

The exe carries no GameMaker version string (FileVersion 1.0.0.0). The
FEAT chunk (`nullish`, `filt+fx`, `subscription`, `gx_mod_wallpaper`, …)
and the TXTR/TGIN layouts put it at GMS 2022.9 or later.

## FMOD banks (`sound/Desktop`)

- FMOD Studio 2.2.9, through the `fmod_gms` extension (25 `fmod_*` functions
  are called; `fmod_event_one_shot_3d` alone has 575 call sites).
- `music.bank`: RIFF/FEV with one FSB5 holding 143 Vorbis samples (183 MB).
- `sfx.bank`: one FSB5 holding 544 Vorbis samples (16 MB).

## Other extensions

- `Steamworks`: stub (achievements can map to nothing or a local list).
- `gameframe_native`: borderless-window helpers, no-op on Vita.

### Collision masks (SPRT)

After the frame list: u32 mask count, then each mask as 1 bit per pixel (MSB first),
rows padded to whole bytes ((width + 7) / 8 * height bytes), the whole block padded to 4 bytes.
`sepMasks` (SPRT +44): 0 = rectangle, 1 = precise, 2 = rotated rectangle; bbox mode at +40.
19 sprites use precise masks, including `spr_slope`, `spr_slope2`, `spr_slope3`,
`spr_rampslope` and `spr_tile_collision_frames` (180 frames). Precise masks have either
one mask or one per frame.

### Sprite fonts (runtime behaviour the game relies on)

- Proportional glyphs advance by their trimmed width + sep and are drawn without the
  horizontal trim offset. Unmapped characters (the game's maps have no space) advance
  by the widest glyph + sep (the GameMaker manual documents this).
- The sprite origin is not applied when drawing text. The game reads it itself via
  `font_get_info(font).spriteIndex` and `sprite_get_x/yoffset` in `scr_compile_icon_text`
  and `scr_draw_text_arr`.

### Nine-slice (SPRT v3)

The special header (SPRT +56: -1, version, type, then for version >= 2 speed and speed type)
ends in version 3 with a sequence offset and a nine-slice offset. The nine-slice block is
Left, Top, Right, Bottom (i32), Enabled (i32) and five tile modes (left, top, right, bottom,
centre: 0 stretch, 1 repeat, 2 mirror, 3 blank repeat, 4 hide). 22 sprites have it enabled,
among them `spr_tutorialbubble` (32 px borders, edges repeat, centre stretches; drawn at
about 9x scale by the tutorial text box) and the `spr_peppattern*` sprites (no borders,
centre repeats).

### Runtime behaviour the game relies on (play-test fixes)

- Equal-depth instances draw newest first.
- A background layer without a sprite fills the view with its blend colour (`rank_room`
  is white this way).
- Filled `draw_rectangle` covers x1..x2 exclusive of the far edge; `obj_drawcontroller`
  draws its off-room borders as `draw_rectangle(-50, -50, 0, room_height + 50)` and must
  not cover column 0.
- `instance_destroy()` inside a Destroy event must not re-run it (`obj_hungrypillar` does
  this and adds score in the event).
- Deactivation takes effect at once: `obj_rank` Alarm 0 calls `textures_offload`, whose
  `obj_loadingscreen` deactivates everything; `obj_rank` Alarm 1 (`with (obj_player) room =
  backtohubroom`) must wait until the loading screen reactivates the instances.

## pt.pak (our texture pack, made by ptconvert)

Little-endian. Header: `"PTPK"`, u32 version (1), u32 nitems, u32 natlas, u32 items_off,
u32 atlas_off, u32 datawin_size, u32 tpag_check (FNV-1a over every TPAG item's source
width, height and page, so a pack made from another data.win is refused).

- Items (8 bytes each, one per TPAG item, same order): u32 atlas, u16 x, u16 y, the
  item's new position inside that atlas.
- Atlases (20 bytes each): u16 w, u16 h, u8 format, 3 bytes padding, u32 offset,
  u32 length, u32 group.
- Format 0 = RGBA8 (w*h*4 bytes). Format 1 = P8: a 1024-byte RGBA8 palette (256 entries),
  then w*h index bytes.

One atlas per sprite, tileset or font (leftover items grouped by source page),
shelf-packed up to 2048x2048 with a 1-pixel gap; identical item rectangles are stored
once. When a pack is used, data.win is read only up to its TXTR table.

## Vita / vitaGL notes

- Paletted textures: `glColorTable(GL_COLOR_TABLE, ...)` must come before
  `glTexImage2D(..., GL_COLOR_INDEX8_EXT, ..., GL_RED, GL_UNSIGNED_BYTE, idx)`; vitaGL
  attaches its one current colour table at upload and frees it on the next glColorTable
  call, so the runtime takes ownership (`color_table = NULL`) and frees it later itself.
- Vita3K: colour glClear is invisible, writes reach the host file only on close,
  `sceIoOpen` append mode is ignored, and `shd_pal_swapper` (dynamic loop with texture
  fetches) stalls `vglSwapBuffers` while Vita3K's memory grows by GBs.
- The game's own idle jumpscare in the main menu ends the game (about 6300 frames after
  boot); this is intended, PC and Vita alike.
