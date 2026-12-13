"""Tests the builder as a player has it: unpacks the ZIP into a folder with spaces and accents, runs
it with both folders given (so it asks nothing) and checks what it saves.

usage: python builder/tests/run.py <empty folder to work in> ["Pizza Tower"] [quick]
       quick: only the cases that stop before the work
The folder needs about 1 GB; what the test made in it is deleted again at the end.
"""
import hashlib
import os
import shutil
import subprocess
import sys
import time
import zipfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
quick = 'quick' in sys.argv
args = [a for a in sys.argv[1:] if a != 'quick']
BASE = os.path.abspath(args[0])
GAME = os.path.abspath(args[1] if len(args) > 1 else os.path.join(ROOT, 'Pizza Tower'))
TOP = os.path.join(BASE, 'Test é ü 日本 (1)')
BANKS = ['sound/Desktop/Master.bank', 'sound/Desktop/sfx.bank', 'sound/Desktop/music.bank']
bad = 0


def check(name, ok, more=''):
    global bad
    bad += not ok
    print('%-4s %s %s' % ('ok' if ok else 'BAD', name, more), flush=True)


def sha(path):
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        while b := f.read(1 << 20):
            h.update(b)
    return h.hexdigest()


def run(*a):
    r = subprocess.run([EXE, *a], stdin=subprocess.DEVNULL, capture_output=True, timeout=900)
    return r.returncode, r.stdout.decode('utf-8', 'replace'), r.stderr.decode('utf-8', 'replace')


def game_copy(name, data_win=None, leave_out=()):
    """a folder like the game's; the big files are links, so it costs nothing"""
    d = os.path.join(TOP, name)
    os.makedirs(os.path.join(d, 'sound', 'Desktop'))
    os.makedirs(os.path.join(d, 'lang'))
    for f in ['data.win', 'lang/english.txt', *BANKS]:
        if f in leave_out:
            continue
        if f == 'data.win' and data_win is not None:
            open(os.path.join(d, f), 'wb').write(data_win)
        else:
            os.link(os.path.join(GAME, f), os.path.join(d, f))
    return d


def work_folders():
    t = os.environ['TEMP']
    return [n for n in os.listdir(t) if n.startswith('PizzaTowerBuilder-work')]


assert not os.path.exists(TOP), TOP + ' is there already'
zipfile.ZipFile(os.path.join(ROOT, 'builder', 'dist', 'PizzaTowerBuilder-windows.zip')).extractall(TOP)
BUILDER = os.path.join(TOP, 'PizzaTowerBuilder')
EXE = os.path.join(BUILDER, 'PizzaTowerBuilder.exe')
OUT = os.path.join(TOP, 'Saved ñ')
os.makedirs(OUT)
try:
    before = work_folders()
    win = open(os.path.join(GAME, 'data.win'), 'rb').read()
    changed = bytearray(win)
    changed[len(win) // 2] ^= 1
    empty = os.path.join(TOP, 'empty')
    os.makedirs(empty)
    for name, folder, want in (
            ('no game in the folder', empty, 'no data.win'),
            ('no such folder', os.path.join(TOP, 'nothing'), 'no data.win'),
            ('another size', game_copy('g1', win + b'x'), 'not the version'),
            ('one byte changed', game_copy('g2', bytes(changed)), 'not the version'),
            ('no sounds', game_copy('g3', None, BANKS[1:2]), 'sound files'),
            ('no texts', game_copy('g4', None, ['lang/english.txt']), 'lang folder')):
        code, out, err = run(folder, OUT)
        check(name, code == 1 and want in out and not err, '' if want in out else out + err)
    for gone in ('PizzaTower.vpk', 'files/sound.txt', 'files/layout.txt', 'files/compiler/zig.exe'):
        p = os.path.join(BUILDER, gone)
        os.rename(p, p + '.off')
        code, out, err = run(GAME, OUT)
        os.rename(p + '.off', p)
        check('without ' + gone, code == 1 and 'missing' in out and 'Unpack' in out)
    check('nothing was saved', os.listdir(OUT) == [])

    if not quick:
        # as on a memory card that has been played on already
        os.makedirs(os.path.join(OUT, 'tai'))
        data = os.path.join(OUT, 'data', 'PizzaTower')
        os.makedirs(os.path.join(data, 'saves'))
        mine = {'saves/saveData1.ini': 'my save', 'saveData.ini': 'my settings', 'log.txt': 'log', 'data.win': 'old'}
        for n, text in mine.items():
            open(os.path.join(data, n), 'w').write(text)
        t = time.time()
        code, out, err = run(GAME, OUT)
        check('full run', code == 0 and not err, '%.0f s' % (time.time() - t))
        print(''.join('     ' + s.split('\r')[-1] + '\n' for s in out.replace('\r\n', '\n').split('\n')))
        got = {os.path.relpath(os.path.join(d, n), OUT).replace(os.sep, '/') for d, _, ns in os.walk(OUT) for n in ns}
        want = {'PizzaTower.vpk'} | {'data/PizzaTower/' + n for n in [*mine, 'pt.pak', 'pt.snd', 'pt.code']}
        lang = ['lang/' + os.path.relpath(os.path.join(d, n), os.path.join(GAME, 'lang')).replace(os.sep, '/')
                for d, _, ns in os.walk(os.path.join(GAME, 'lang')) for n in ns]
        want |= {'data/PizzaTower/' + n for n in lang}
        check('the right files', got == want, '%d' % len(got) if got == want else str(sorted(got ^ want)[:9]))
        check('game files the same', all(sha(os.path.join(data, n)) == sha(os.path.join(GAME, n)) for n in ['data.win', *lang]))
        check('VPK the same', sha(os.path.join(OUT, 'PizzaTower.vpk')) == sha(os.path.join(ROOT, 'runtime/vita/build/PizzaTower.vpk')))
        check('saves are still there', all(open(os.path.join(data, n)).read() == s for n, s in mine.items() if n != 'data.win'))
        # made by runtime/sndconv.py and by ptconvert, if they are there
        for n, ref in (('pt.snd', os.path.join(GAME, 'pt.snd')), ('pt.pak', os.path.join(GAME, 'pt.pak')), ('pt.code', os.path.join(GAME, 'pt.code'))):
            a = sha(os.path.join(data, n))
            print('     %s %d %s%s' % (n, os.path.getsize(os.path.join(data, n)), a[:12],
                                       ' SAME as ' + ref if os.path.exists(ref) and sha(ref) == a else ''))
    check('no work folder is left', work_folders() == before, str(work_folders()))
finally:
    shutil.rmtree(TOP)       # only what this test made
print('%d problems' % bad)
sys.exit(bad > 0)
