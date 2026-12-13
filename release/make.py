"""Puts together what gets published: release/upload/ with the VPK, the source, the source of the
libraries in the VPK, and the builder ZIPs. Uploads nothing.

usage: python release/make.py licenses     # writes runtime/vita/licenses.txt; then build the VPK
       python release/make.py libraries    # release/upload/PizzaTowerLibraries-source.zip (uses WSL)
       python release/make.py              # the rest, from the finished VPK and builder/dist

Only the files named in SOURCE go into the source ZIP. No game files, nothing from out/ except the
two small tables the builder needs.
"""
import hashlib
import os
import re
import shutil
import subprocess
import sys
import zipfile
import zlib

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
UP = os.path.join(HERE, 'upload')
TEXTS = os.path.join(HERE, 'licenses')

# folder: which files in it (no subfolders)
SOURCE = {
    '': r'LICENSE',
    'runtime': r'.*\.py',
    'runtime/src': r'.*\.[ch]',
    'runtime/third_party/stb_vorbis': r'stb_vorbis\.c',
    'runtime/vita': r'CMakeLists\.txt|.*\.sh|linkpad\.c|licenses\.txt',
    'runtime/vita/sce_sys': r'icon0\.png',
    'runtime/vita/sce_sys/livearea/contents': r'.*\.(png|xml)',
    'builder': r'.*\.py',
    'builder/program': r'.*\.[ch]|README\.txt|layout\.txt',
    'builder/program/licenses': r'.*\.txt',
    'builder/tests': r'.*\.py',
    'tools': r'.*\.py|qoi\.c',
    'notes': r'.*\.md',
    'out': r'detune_gain\.json',
    'out/sound': r'vorbis_setups\.bin',
    'release': r'make\.py|README\.md',
    'release/licenses': r'.*\.txt',
    'release/images': r'.*\.png',
}

LIBS = [
    ('vitaGL', 'https://github.com/Rinnegatamante/vitaGL', '7635e3ceb3c52e34ca2e51d2281628d6c756a35b', '~/vitasrc/vitaGL',
     'LGPL version 3 or later', 'Copyright 2017-2020 Rinnegatamante'),
    ('vitaShaRK', 'https://github.com/Rinnegatamante/vitaShaRK', 'df24065e65098b2d1ac533760109ad4367573f28', '~/vitasrc/vitaShaRK',
     'LGPL version 3 or later', 'Copyright 2017-2020 Rinnegatamante'),
    ('SceShaccCgExt', 'https://github.com/bythos14/SceShaccCgExt', '102192366c25fe7b8fec073d665494b6172605c3', '~/vita/src/SceShaccCgExt',
     'LGPL version 2.1', 'by bythos14'),
]
INTRO = '''Pizza Tower for PS Vita (unofficial port): licences

Pizza Tower and its art belong to their owners. This port is not made or supported
by them, and the game's files are not part of it.

The port's own code is under the MIT licence (1 below).

This program uses vitaGL, vitaShaRK and SceShaccCgExt. They are covered by the GNU
Lesser General Public License (LGPL), whose text is below (2 to 4):

%s
You may change these libraries and build the program with your changed version, and
you may take the program apart to find errors in such a version. The source of the
port and of these libraries, with everything needed to build it, is published
together with this program (PizzaTowerVita-source.zip and
PizzaTowerLibraries-source.zip on the same release page).
vitaGL is unchanged and built with NO_SPLASHSCREEN=1. SceShaccCgExt: the code of this
version is also in the version its author put under the LGPL
(d3c83efceedeca3be863d0c1f19bb145daf1685f); it is used here under that licence.

Other parts and their texts (5 and on): math-neon, taiHEN, vita-headers, newlib,
stb_vorbis and stb_dxt, xxHash, and a table from bzip2. The compiler's own runtime
libraries (GCC) come under the GCC Runtime Library Exception.
'''
ORDER = [('MIT licence of the port', '../../LICENSE'), ('GNU Lesser General Public License, version 3 (vitaGL, vitaShaRK)', 'LGPL-3.txt'),
         ('GNU General Public License, version 3 (part of the LGPL version 3)', 'GPL-3.txt'),
         ('GNU Lesser General Public License, version 2.1 (SceShaccCgExt)', 'LGPL-2.1.txt'), ('math-neon', 'math-neon.txt'),
         ('taiHEN', 'taiHEN.txt'), ('vita-headers', 'vita-headers.txt'), ('stb_vorbis, stb_dxt', 'stb.txt'), ('xxHash', 'xxHash.txt'),
         ('bzip2', 'bzip2.txt'), ('newlib', 'newlib.txt')]


def read(p):
    return open(p, encoding='utf-8').read().replace('\r\n', '\n')


def licenses():
    libs = ''.join('  %s, %s, %s\n    %s\n    version %s\n' % (n, who, lic, url, rev) for n, url, rev, _, lic, who in LIBS)
    out = [INTRO % libs]
    for i, (title, name) in enumerate(ORDER, 1):
        out.append('\n' + '=' * 78 + '\n%d. %s\n' % (i, title) + '=' * 78 + '\n\n' + read(os.path.join(TEXTS, name)).strip('\n') + '\n')
    with open(os.path.join(ROOT, 'runtime', 'vita', 'licenses.txt'), 'w', encoding='utf-8', newline='\n') as f:
        f.write(''.join(out))


def libraries():
    """the exact commits, as git has them"""
    os.makedirs(UP, exist_ok=True)
    out = os.path.join(UP, 'PizzaTowerLibraries-source.zip')
    with zipfile.ZipFile(out, 'w', zipfile.ZIP_DEFLATED) as z:
        for name, url, rev, where, _, _ in LIBS:
            tmp = os.path.join(HERE, name + '.zip')
            with open(tmp, 'wb') as f:
                subprocess.check_call(['wsl', '-e', 'bash', '-c', 'git -C %s archive --format=zip --prefix=%s/ %s' % (where, name, rev)], stdout=f)
            with zipfile.ZipFile(tmp) as a:
                for i in a.infolist():
                    if i.is_dir():
                        continue
                    d = a.read(i)
                    if i.filename == 'SceShaccCgExt/LICENSE':
                        d = open(os.path.join(TEXTS, 'LGPL-2.1.txt'), 'rb').read()
                    z.writestr(zipfile.ZipInfo(i.filename, i.date_time), d, zipfile.ZIP_DEFLATED)
            os.remove(tmp)
        z.writestr('README.txt', 'The libraries in PizzaTower.vpk, as they were built into it.\n\n'
                   + ''.join('%s: %s, version %s\n' % (n, url, rev) for n, url, rev, *_ in LIBS)
                   + '\nvitaGL was built with NO_SPLASHSCREEN=1 (runtime/vita/vitagl.sh in the port\'s source).\n'
                     'SceShaccCgExt: its LICENSE file here is the one from version\n'
                     'd3c83efceedeca3be863d0c1f19bb145daf1685f, with which the author put the code under the LGPL.\n')
    print('wrote', out)


def source_files():
    for folder, names in SOURCE.items():
        d = os.path.join(ROOT, folder)
        for n in sorted(os.listdir(d)):
            if os.path.isfile(os.path.join(d, n)) and re.fullmatch(names, n):
                yield (folder + '/' if folder else '') + n


def main():
    if 'licenses' in sys.argv:
        return licenses()
    if 'libraries' in sys.argv:
        return libraries()
    os.makedirs(UP, exist_ok=True)
    vpk = os.path.join(ROOT, 'runtime', 'vita', 'build', 'PizzaTower.vpk')
    lic = read(os.path.join(ROOT, 'runtime', 'vita', 'licenses.txt')).encode()
    with zipfile.ZipFile(vpk) as z:
        assert z.read('licenses.txt') == lic, 'the VPK has no licences or old ones: build it again'
    shutil.copyfile(vpk, os.path.join(UP, 'PizzaTower.vpk'))
    out = os.path.join(UP, 'PizzaTowerVita-source.zip')
    with zipfile.ZipFile(out, 'w', zipfile.ZIP_DEFLATED, compresslevel=9) as z:
        for rel in source_files():
            # the public README (with its pictures) takes the place of the development notes in the main folder
            name = re.sub(r'^release/(README\.md|images/)', r'\1', rel)
            data = open(os.path.join(ROOT, rel), 'rb').read()
            if rel.endswith('.sh'):
                data = data.replace(b'\r\n', b'\n')
            zi = zipfile.ZipInfo.from_file(os.path.join(ROOT, rel), 'PizzaTowerVita/' + name)
            zi.create_system = 3
            zi.external_attr = (0o100755 if rel.endswith('.sh') else 0o100644) << 16
            z.writestr(zi, data, zipfile.ZIP_DEFLATED, 9)
    crc = zlib.crc32(open(vpk, 'rb').read())
    for system in ('windows', 'linux'):
        n = 'PizzaTowerBuilder-%s.zip' % system
        with zipfile.ZipFile(os.path.join(ROOT, 'builder', 'dist', n)) as z:
            assert zlib.crc32(z.read('PizzaTowerBuilder/PizzaTower.vpk')) == crc, n + ' has another VPK: run builder/build.py'
        shutil.copyfile(os.path.join(ROOT, 'builder', 'dist', n), os.path.join(UP, n))
    for n in sorted(os.listdir(UP)):
        d = open(os.path.join(UP, n), 'rb').read()
        print('%-36s %6.1f MB  %08X  sha256 %s' % (n, len(d) / 1e6, zlib.crc32(d), hashlib.sha256(d).hexdigest()[:16]))


if __name__ == '__main__':
    main()
