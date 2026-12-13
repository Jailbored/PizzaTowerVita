"""Makes the builder: a program that turns a Steam copy of Pizza Tower into the Vita's data folder.

usage: python builder/build.py [windows] [linux] [linux-arm] [mac-apple-chip] [mac-intel] ["Pizza Tower"]

Output: builder/dist/PizzaTowerBuilder-<system>.zip, and for Windows the same unpacked next to it. With no
system named it makes those whose compiler is there (see SYSTEMS).

The program (builder/program) asks for the game's folder, converts the pictures and sounds and
compiles the game's scripts on the player's own computer. No game files and no compiled scripts
go into it. Run this again after building a new VPK (it goes next to the program) and after
changing the texture packer, the sound converter, the translator (aot_gen.c, aot_api.h, gm.h) or
program/layout.txt (make_layout.py).
It needs your own copy of the game (default: the "Pizza Tower" folder next to builder/) for the
sound event list, asked from the game's own fmodstudio.dll: names, lengths, parameters.
"""
import hashlib
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import tarfile
import zipfile
import zlib

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
ZIG = os.environ.get('ZIG', r'C:\Code\Builder\tools\zig-windows-x86_64-0.13.0\zig.exe')
BUILD = os.path.join(HERE, 'build')
VPK = os.path.join(ROOT, 'runtime', 'vita', 'build', 'PizzaTower.vpk')
LAYOUT = os.path.join(HERE, 'program', 'layout.txt')
TOOLS = os.path.join(HERE, 'tools')      # Zig 0.13.0 for the other systems, as downloaded from ziglang.org/download
# system: (target, the compiler that goes with it: a folder or a download, the program's name, libraries)
SYSTEMS = {
    'windows': ('x86_64-windows-gnu', os.path.dirname(ZIG), 'PizzaTowerBuilder.exe', ['-lshell32', '-lole32', '-luuid', '-ladvapi32']),
    'linux': ('x86_64-linux-musl', os.path.join(TOOLS, 'zig-linux-x86_64-0.13.0.tar.xz'), 'PizzaTowerBuilder', []),
    'linux-arm': ('aarch64-linux-musl', os.path.join(TOOLS, 'zig-linux-aarch64-0.13.0.tar.xz'), 'PizzaTowerBuilder', []),
    'mac-apple-chip': ('aarch64-macos', os.path.join(TOOLS, 'zig-macos-aarch64-0.13.0.tar.xz'), 'PizzaTowerBuilder', []),
    'mac-intel': ('x86_64-macos', os.path.join(TOOLS, 'zig-macos-x86_64-0.13.0.tar.xz'), 'PizzaTowerBuilder', []),
}

# for README.txt
START = {
    'windows': 'Start PizzaTowerBuilder.exe.',
    'linux': '''Open a terminal in the folder, type this and press Enter:
      ./PizzaTowerBuilder''',
    'mac': '''Your Mac blocks programs that Apple does not know. To allow this one, open
   Terminal, type this with a space at the end:
      xattr -dr com.apple.quarantine
   then drag the PizzaTowerBuilder folder into the Terminal window and press
   Enter. Now double-click the PizzaTowerBuilder program in the folder.''',
}
GAME = {'mac': '''

Steam does not install Pizza Tower on a Mac. Copy the game's folder from a
Windows PC to the Mac and choose that one. macOS 11.7 or newer is needed.'''}

sys.path.insert(0, os.path.join(ROOT, 'runtime'))


def sound_info(game):
    """files/sound.txt: what the sound converter can't work out from the banks alone (see
    runtime/sndconv.py); read_info in program/sound.c explains the lines"""
    import sndconv
    events, gparams = sndconv.studio_info(game)
    params, lines = {}, []

    def bits(x):
        return '%08x' % struct.unpack('<I', struct.pack('<f', x))[0]

    def number(p):
        line = 'P %s %s %s %s %d %s' % (p['guid'].hex(), bits(p['min']), bits(p['max']), bits(p['default']), p['flags'], p['name'])
        return params.setdefault(line, len(params))
    lines += ['G %d' % number(p) for p in gparams]
    for g, e in events.items():
        par = [number(p) for p in e['params']]
        lines.append(' '.join(map(str, ['E', g.hex(), e['length'], int(e['oneshot']), int(e['is3d']), len(par), *par, e['path']])))
    d = open(sndconv.CACHE, 'rb').read()
    o = 0
    while o + 8 <= len(d):
        crc, n = struct.unpack_from('<II', d, o)
        lines.append('S %08x %s' % (crc, d[o + 8:o + 8 + n].hex()))
        o += 8 + n
    detune = json.load(open(os.path.join(ROOT, 'out', 'detune_gain.json')))
    lines += ['D %s %s' % (bits(v), k) for k, v in detune.items()]
    return '\n'.join([*params, *lines]) + '\n'


def make_program(target, out, libs, version):
    import build as runtime_build      # runtime/build.py: the list of the runtime's files
    src = os.path.join(ROOT, 'runtime', 'src')
    files = [os.path.join(src, f) for f in runtime_build.CORE + ['gfx_null.c', 'aot_gen.c']]
    files += [os.path.join(ROOT, 'tools', 'qoi.c')] + [os.path.join(HERE, 'program', f) for f in ('translate.c', 'code.c', 'sound.c', 'plat.c', 'main.c')]
    subprocess.check_call([ZIG, 'cc', '-target', target, '-O2', '-s', '-std=gnu11', '-w', '-D_USE_MATH_DEFINES',
                           '-DGM_QOI_STATIC', '-DGAME_VERSION="%s"' % version, '-I', src, '-o', out, *files, *libs])


def copy_compiler(zig, out):
    """the parts of a Zig download that compiling for the Vita needs (190 of 330 MB)"""
    exe = 'zig.exe' if os.path.exists(os.path.join(zig, 'zig.exe')) else 'zig'
    parts = [exe, 'lib/c.zig', 'lib/compiler_rt.zig', 'lib/compiler_rt', 'lib/std', 'lib/include',
                 'lib/libc/include/generic-musl', 'lib/libc/include/arm-linux-musl']
    if zig.endswith('.tar.xz'):
        with tarfile.open(zig) as t:
            for m in t:
                name = m.name.partition('/')[2]
                if m.isfile() and '..' not in name.split('/') and any(name == p or name.startswith(p + '/') for p in parts):
                    b = os.path.join(out, name)
                    os.makedirs(os.path.dirname(b), exist_ok=True)
                    with open(b, 'wb') as f:
                        shutil.copyfileobj(t.extractfile(m), f)
        return
    for name in parts:
        a, b = os.path.join(zig, name), os.path.join(out, name)
        if os.path.isdir(a):
            shutil.copytree(a, b, dirs_exist_ok=True)
        else:
            os.makedirs(os.path.dirname(b), exist_ok=True)
            shutil.copy2(a, b)


def make_zip(folder, out, programs):
    with zipfile.ZipFile(out, 'w', zipfile.ZIP_DEFLATED, compresslevel=9) as z:
        for d, dirs, names in os.walk(folder):
            dirs.sort()
            for n in sorted(names):
                path = os.path.join(d, n)
                rel = os.path.relpath(path, os.path.dirname(folder)).replace(os.sep, '/')
                zi = zipfile.ZipInfo.from_file(path, rel)
                zi.create_system = 3       # so that Linux and macOS see which files are programs
                zi.external_attr = (0o100755 if n in programs else 0o100644) << 16
                zi.compress_type = zipfile.ZIP_DEFLATED
                with open(path, 'rb') as f:
                    z.writestr(zi, f.read())


def main():
    args = sys.argv[1:]
    want = [a for a in args if a in SYSTEMS] or [s for s in SYSTEMS if os.path.exists(SYSTEMS[s][1])]
    rest = [a for a in args if a not in SYSTEMS]
    game = os.path.abspath(rest[0] if rest else os.path.join(ROOT, 'Pizza Tower'))
    os.makedirs(BUILD, exist_ok=True)
    win = open(os.path.join(game, 'data.win'), 'rb').read()
    # the version the game itself shows, for the message about other versions
    english = open(os.path.join(game, 'lang', 'english.txt'), encoding='utf-8').read()
    version = re.search(r'^game_version\s*=\s*"(.*?)"', english, re.M)[1]
    layout = open(LAYOUT).readline().split()
    assert layout == ['data.win', str(len(win)), hashlib.sha256(win).hexdigest()], 'layout.txt is for another data.win: run make_layout.py'
    info = os.path.join(BUILD, 'sound.txt')
    with open(info, 'w', encoding='utf-8', newline='\n') as f:
        f.write(sound_info(game))
    for system in want:
        target, zig, name, libs = SYSTEMS[system]
        folder = os.path.join(HERE, 'dist', system, 'PizzaTowerBuilder')
        files = os.path.join(folder, 'files')
        os.makedirs(files, exist_ok=True)
        for a in (info, LAYOUT, os.path.join(ROOT, 'runtime', 'src', 'aot_api.h'), os.path.join(ROOT, 'runtime', 'src', 'gm.h')):
            shutil.copyfile(a, os.path.join(files, os.path.basename(a)))
        shutil.copyfile(VPK, os.path.join(folder, os.path.basename(VPK)))
        make_program(target, os.path.join(folder, name), libs, version)
        copy_compiler(zig, os.path.join(files, 'compiler'))
        shutil.copytree(os.path.join(HERE, 'program', 'licenses'), os.path.join(files, 'licenses'), dirs_exist_ok=True)
        readme = open(os.path.join(HERE, 'program', 'README.txt'), encoding='utf-8').read()
        kind = system.partition('-')[0]
        readme = readme.replace('{start}', START[kind]).replace('{game}', GAME.get(kind, ''))
        with open(os.path.join(folder, 'README.txt'), 'w', encoding='utf-8', newline='\r\n' if system == 'windows' else '\n') as f:
            f.write(readme)
        out = os.path.join(HERE, 'dist', 'PizzaTowerBuilder-%s.zip' % system)
        make_zip(folder, out, (name, 'zig', 'zig.exe'))
        if system != 'windows':
            shutil.rmtree(folder)        # it is of no use unpacked here
            os.rmdir(os.path.dirname(folder))
        print('wrote %s (%.0f MB; VPK %08X)' % (out, os.path.getsize(out) / 1e6, zlib.crc32(open(VPK, 'rb').read())))


if __name__ == '__main__':
    main()
