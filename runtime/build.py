"""Builds the PC programs with Zig's C compiler.

usage: python build.py [debug] [poison] [headless|window|convert]
       poison: freed values are overwritten (finds use after release); makes build/*_poison.exe
Output: build/ptheadless.exe (no window), build/pizzatower.exe (SDL2 + OpenGL)
and build/ptconvert.exe (makes the texture pack for the Vita build)

The window build links SDL2 from the MinGW development package (set SDL2_DIR,
default: the copy the Builder project downloaded) and copies SDL2.dll next to it.
"""
import os
import shutil
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ZIG = os.environ.get('ZIG', r'C:\Code\Builder\tools\zig-windows-x86_64-0.13.0\zig.exe')
SDL2 = os.environ.get('SDL2_DIR', r'C:\Code\Builder\runtime\third_party\SDL2-2.30.9\x86_64-w64-mingw32')

CORE = ['value.c', 'data.c', 'vm.c', 'instance.c', 'builtins.c', 'builtins_vars.c',
        'builtins_core.c', 'builtins_game.c', 'draw.c', 'bzip2.c', 'collision.c', 'particles.c', 'pack.c', 'prof.c', 'prof_thread.c', 'levelselect.c', 'native.c',
        'aot_load.c', 'codefile.c', 'audio.c', 'audio_vorbis.c', 'audio_fx.c', 'png.c', 'ttf.c']
POISON = 'poison' in sys.argv[1:]
QOI = os.path.join(HERE, '..', 'tools', 'qoi.c')


def compile_exe(name, srcs, extra, debug):
    out = os.path.join(HERE, 'build')
    if POISON:
        name = name.replace('.exe', '_poison.exe')
    os.makedirs(out, exist_ok=True)
    flags = ['-std=c11', '-Wall', '-Wno-unused-function', '-D_USE_MATH_DEFINES', '-DGM_QOI_STATIC']
    flags += ['-g', '-O0', '-fsanitize=undefined'] if debug else ['-O2', '-g']
    if POISON:
        flags.append('-DPT_POISON')
    files = [os.path.join(HERE, 'src', s) for s in srcs] + [QOI]
    cmd = [ZIG, 'cc', *flags, '-o', os.path.join(out, name), *files, *extra]
    print('building', name)
    r = subprocess.call(cmd)
    if r:
        sys.exit(r)
    return out


def main():
    args = sys.argv[1:]
    debug = 'debug' in args
    which = [a for a in args if a in ('headless', 'window', 'convert')] or ['headless', 'window', 'convert']
    if 'headless' in which:
        compile_exe('ptheadless.exe', CORE + ['gfx_null.c', 'sampler.c', 'main_headless.c'], ['-ldbghelp'], debug)
    if 'convert' in which:
        compile_exe('ptconvert.exe', CORE + ['gfx_null.c', 'aot_gen.c', 'main_convert.c'], [], debug)
    if 'window' in which:
        out = compile_exe('pizzatower.exe', CORE + ['gfx_gl.c', 'gfx_mt.c', 'main_sdl.c'],
                          ['-I', os.path.join(SDL2, 'include', 'SDL2'),
                           os.path.join(SDL2, 'lib', 'libSDL2main.a'),
                           os.path.join(SDL2, 'lib', 'libSDL2.dll.a')], debug)
        shutil.copyfile(os.path.join(SDL2, 'bin', 'SDL2.dll'), os.path.join(out, 'SDL2.dll'))


if __name__ == '__main__':
    main()
