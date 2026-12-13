"""Compares two texture packs picture by picture (their layout may differ): python packcmp.py a.pak b.pak"""
import struct
import sys
import numpy as np


def lz4(src, raw):
    out = bytearray()
    i, n = 0, len(src)
    while i < n:
        t = src[i]; i += 1
        l = t >> 4
        if l == 15:
            while True:
                b = src[i]; i += 1; l += b
                if b != 255: break
        out += src[i:i + l]; i += l
        if i >= n: break
        off = src[i] | src[i + 1] << 8; i += 2
        m = t & 15
        if m == 15:
            while True:
                b = src[i]; i += 1; m += b
                if b != 255: break
        m += 4
        if off >= m:
            s = len(out) - off; out += out[s:s + m]
        else:
            p = bytes(out[-off:]); out += (p * (m // off + 1))[:m]
    assert len(out) == raw
    return bytes(out)


class Pack:
    def __init__(self, path):
        self.d = open(path, 'rb').read()
        h = struct.unpack_from('<4s7I', self.d, 0)
        self.n, self.na, io, ao = h[2:6]
        self.tail = h[6:]
        self.items = [struct.unpack_from('<IHH', self.d, io + 8 * i) for i in range(self.n)]
        self.recs = [struct.unpack_from('<HHBB2x3I', self.d, ao + 20 * i) for i in range(self.na)]
        self.cache = {}

    def atlas(self, a):
        if a not in self.cache:
            w, h, fmt, codec, off, ln, _ = self.recs[a]
            raw = 1024 + w * h if fmt == 1 else w * h * 4
            b = self.d[off:off + ln]
            b = lz4(b, raw) if codec else b
            if fmt == 1:
                px = np.frombuffer(b, '<u4', 256)[np.frombuffer(b, np.uint8, w * h, 1024)]
            else:
                px = np.frombuffer(b, '<u4')
            px = np.where(px >> 24, px, 0).reshape(h, w)
            if len(self.cache) > 40:
                self.cache.pop(next(iter(self.cache)))
            self.cache[a] = px
        return self.cache[a]


def sizes(win):
    d = open(win, 'rb').read()
    o = 8
    while d[o:o + 4] != b'TPAG':
        o += 8 + struct.unpack_from('<I', d, o + 4)[0]
    n = struct.unpack_from('<I', d, o + 8)[0]
    return [struct.unpack_from('<HH', d, p + 4) for p in struct.unpack_from('<%dI' % n, d, o + 12)]


A, B = Pack(sys.argv[1]), Pack(sys.argv[2])
sz = sizes(sys.argv[3])
assert A.n == B.n == len(sz) and A.tail == B.tail, (A.n, B.n, A.tail, B.tail)
bad = moved = 0
for i in sorted(range(A.n), key=lambda i: A.items[i]):
    (a, x, y), (b, u, v) = A.items[i], B.items[i]
    if a == 0xffffffff or b == 0xffffffff:
        bad += a != b
        continue
    w, h = sz[i]
    moved += (a, x, y) != (b, u, v)
    # the picture with its ring of edge pixels
    p, q = A.atlas(a)[y - 1:y + h + 1, x - 1:x + w + 1], B.atlas(b)[v - 1:v + h + 1, u - 1:u + w + 1]
    bad += p.shape != (h + 2, w + 2) or not np.array_equal(p, q)
print('%d pictures, %d at another place, %d different; %d and %d atlases' % (A.n, moved, bad, A.na, B.na))
