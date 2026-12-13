"""Decode every texture page and report what each one would cost on the Vita.

usage: python analyze_textures.py <data.win> <out.json>

For each page: unique RGBA colours (P8 is lossless when <= 256), share of
fully transparent / fully opaque pixels, and the bounding box of used pixels.
"""
import bz2
import ctypes
import json
import os
import sys

import numpy as np

from gmdata import GMData

HERE = os.path.dirname(os.path.abspath(__file__))
qoi = ctypes.CDLL(os.path.join(HERE, 'qoi.dll'))


def decode_page(gm, tex):
    blob = gm.texture_blob(tex)
    if blob[:4] != b'2zoq':
        raise ValueError('unexpected texture format %r' % blob[:4])
    raw = bz2.decompress(blob[12:])
    w, h = tex['width'], tex['height']
    buf = ctypes.create_string_buffer(w * h * 4)
    if qoi.gm_qoi_decode(raw, len(raw), buf, len(buf)) < 0:
        raise ValueError('qoi decode failed')
    return np.frombuffer(buf.raw, dtype=np.uint8).reshape(h, w, 4)


def main():
    gm = GMData(sys.argv[1])
    pages = []
    for i, tex in enumerate(gm.textures()):
        px = decode_page(gm, tex)
        a = px[:, :, 3]
        # Fully transparent pixels all collapse to one palette entry.
        flat = px.reshape(-1, 4).view(np.uint32).ravel().copy()
        flat[a.ravel() == 0] = 0
        colours = len(np.unique(flat))
        used = np.argwhere(a > 0)
        bbox = None
        if len(used):
            (y0, x0), (y1, x1) = used.min(0), used.max(0)
            bbox = [int(x0), int(y0), int(x1) + 1, int(y1) + 1]
        partial = int(((a > 0) & (a < 255)).sum())
        pages.append({
            'index': i, 'width': tex['width'], 'height': tex['height'],
            'colours': colours,
            'transparent': float((a == 0).mean()),
            'partial_alpha_px': partial,
            'bbox': bbox,
        })
        print(f'{i:3d} {tex["width"]}x{tex["height"]} colours={colours:7d} '
              f'clear={pages[-1]["transparent"]:.2f} partial={partial}', flush=True)
    with open(sys.argv[2], 'w') as f:
        json.dump(pages, f, indent=1)


if __name__ == '__main__':
    main()
