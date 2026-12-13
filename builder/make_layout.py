"""Writes builder/program/layout.txt: which scripts go into which part of pt.code.

usage: python builder/make_layout.py ["Pizza Tower"] [out/ptcode]

Needs a finished `python runtime/build_code.py out/ptcode vita`, whose parts it copies: the ones
that fit the console (its memory for code holds 8 of them; the rest was never loaded). The file
holds numbers only: the data.win it fits (size, SHA-256), and the code entries of each part in
pieces of C that take about equally long to compile. The builder program does the rest.
"""
import glob
import hashlib
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
PARTS = 8
PIECE = {'fast': 250_000, 'small': 600_000}   # bytes of C; "fast" code takes ~9 times as long per byte


def main():
    game = sys.argv[1] if len(sys.argv) > 1 else os.path.join(ROOT, 'Pizza Tower')
    d = sys.argv[2] if len(sys.argv) > 2 else os.path.join(ROOT, 'out', 'ptcode')
    size = {}
    for f in sorted(glob.glob(os.path.join(d, 'aot_[0-9]*.c'))):
        t = open(f, encoding='latin-1').read()
        at = [(int(m[1]), m.start()) for m in re.finditer(r'^AOT_FN RValue c(\d+)\(', t, re.M)] + [(0, len(t))]
        for (n, a), (_, b) in zip(at, at[1:]):
            size[n] = b - a
    win = open(os.path.join(game, 'data.win'), 'rb').read()
    out = ['data.win %d %s' % (len(win), hashlib.sha256(win).hexdigest())]
    total, hot = 0, int(os.environ.get('PT_HOT_FUNCS', '500'))
    for p in range(PARTS):
        t = open(os.path.join(d, 'parts', 'part_%03d.c' % p)).read()
        funcs = [int(x) for x in re.search(r'idx\[\] = \{ (.*?) \}', t)[1].split(', ')]
        kind = 'fast' if total < hot else 'small'
        total += len(funcs)
        out.append('part ' + kind)
        piece, n = [], 0
        for f in funcs + [None]:
            if f is None or (piece and n + size[f] > PIECE[kind]):
                out.append('piece ' + ' '.join(map(str, piece)))
                piece, n = [], 0
            if f is not None:
                piece.append(f)
                n += size[f]
    with open(os.path.join(HERE, 'program', 'layout.txt'), 'w', newline='\n') as f:
        f.write('\n'.join(out) + '\n')
    print('%d parts, %d scripts, %d pieces' % (PARTS, total, sum(x.startswith('piece') for x in out)))


if __name__ == '__main__':
    main()
