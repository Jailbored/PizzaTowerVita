# Pizza Tower (PS Vita Unofficial Port)

An unofficial port of the PC (Steam) version of Pizza Tower to the PS Vita. It is a new runtime, written in C, that reads the game's own files and runs its scripts. A v1.1.28 (currently the latest version as of releasing this) copy of the game is required to build the game, the builder will block the game if it is on a different version or has been modified.

<img src="images/1.png" alt="" width="49%"> <img src="images/2.png" alt="" width="49%">

<img src="images/3.png" alt="" width="49%"> <img src="images/4.png" alt="" width="49%">

This port is not made or supported by Tour De Pizza, the makers of the game.
> [!CAUTION]
> The code was written by an AI, specifically Claude. I do this for my own enjoyment without any intention for any gain. See `LICENSE` for what you may do with it and `runtime/vita/licenses.txt` for the libraries it uses.

## Installation

1. Get `PizzaTower.vpk` and the builder for your PC (`PizzaTowerBuilder-windows.zip` or `PizzaTowerBuilder-linux.zip`) from the releases page.
2. Run the builder. It will ask for your Pizza Tower folder, which again needs to be v1.1.28, makes the files the Vita needs and asks where to save them. You will need to place these files in `ux0:data/PizzaTower`.
3. Install `PizzaTower.vpk` with VitaShell.

The Vita needs HENkaku or h-encore with unsafe homebrew turned on, and `ur0:data/libshacccg.suprx`.

Saves are stored in `ux0:data/PizzaTower/saves` (PC saves can be imported to here too). When playing, a log is created in `ux0:data/PizzaTower/log.txt`.

## Gameplay
- A full overclock is required (500Mhz CPU and 200Mhz GPU) for ideal performance. Most rooms are able to reach a relatively smooth 60fps, with some exceptions (most notably the Pillar John room in Pizzascare).
- PS TV support is implemented, with support for the extra buttons on standard controllers. Swap Mode supports up to 2 controllers at once. Rumble works on controllers that have it and can be turned off in Options > Game.
- All of the game's languages are supported. Pick one in Options > Game from the title screen.
- Touching Peppino on the title screen hits him, like clicking on him does on PC.

## What is in here

- `runtime/src/`: the runtime. `data.c` reads data.win, `vm.c` runs the scripts, `instance.c` the objects and rooms, `draw.c` and `gfx_gl.c` draw, `audio.c` plays the FMOD sounds, `main_vita.c` is the Vita program and `main_sdl.c` the PC one.
- `runtime/src/aot_gen.c` translates the game's scripts to C. The builder compiles that on the player's PC into `pt.code`, which the Vita loads (`aot_load.c`).
- `runtime/src/native.c`: a few of the game's scripts that run very often (input, walls, slopes, breaking blocks, looping sounds), written again by hand in C for speed. Without it (`PT_NATIVE=0` on the PC) the game does the same, only slower.
- `runtime/*.py`: PC tools. `sndconv.py` converts the sounds and `build_code.py` makes `pt.code`.
- `runtime/vita/`: the Vita build.
- `builder/`: the builder for players.
- `notes/`: what was found out about the file formats.

## Building the VPK

In Linux or WSL, with [VitaSDK](https://vitasdk.org) in `~/vitasdk` (or `VITASDK` set) and its packages taihen, SceShaccCgExt and math-neon installed:

```
bash runtime/vita/vitagl.sh     # once: gets vitaGL and vitaShaRK and builds them without the splash
bash runtime/vita/build.sh      # makes runtime/vita/build/PizzaTower.vpk
```

To use a changed vitaGL or vitaShaRK, put it in `~/vitasrc/vitaGL` or `~/vitasrc/vitaShaRK` (or set `VITAGL_SRC` / `VITASHARK_SRC`) and run both again. The versions used for the released VPK are named in `runtime/vita/licenses.txt`.

## Building the PC tools and the builder

These need Python 3 and [Zig 0.13.0](https://ziglang.org/download/). Set `ZIG` to the full path of the zig program.

```
python runtime/build.py headless convert     # window also needs the SDL2 MinGW package in SDL2_DIR
python builder/build.py windows "path/to/Pizza Tower"
```

The builder needs a copy of the game for the names and lengths of its sounds, and the finished VPK. For other systems, put their Zig download into `builder/tools`.
