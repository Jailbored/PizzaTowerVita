"""Reader for the GameMaker data.win used by Pizza Tower (GMS 2022.x, bytecode 17).

Only the parts the Vita port needs are decoded. Everything works on the player's
own copy of the game; nothing read here is ever written into the repository.
"""
import struct
import sys


class GMData:
    def __init__(self, path):
        with open(path, 'rb') as f:
            self.d = f.read()
        if self.d[:4] != b'FORM':
            raise ValueError('not a GameMaker data file')
        self.chunks = {}
        off = 8
        while off < len(self.d):
            name = self.d[off:off + 4].decode('ascii')
            size = self.u32(off + 4)
            self.chunks[name] = (off + 8, size)
            off += 8 + size
        self.bytecode = self.d[self.chunks['GEN8'][0] + 1]

    # --- primitives -------------------------------------------------------
    def u8(self, o): return self.d[o]
    def u16(self, o): return struct.unpack_from('<H', self.d, o)[0]
    def u32(self, o): return struct.unpack_from('<I', self.d, o)[0]
    def i32(self, o): return struct.unpack_from('<i', self.d, o)[0]
    def f32(self, o): return struct.unpack_from('<f', self.d, o)[0]

    def str(self, p):
        """String pointers point at the text; its length sits just before it."""
        if p == 0:
            return None
        n = self.u32(p - 4)
        return self.d[p:p + n].decode('utf-8', 'replace')

    def ptr_list(self, o):
        n = self.u32(o)
        return [self.u32(o + 4 + i * 4) for i in range(n)]

    def id_list(self, o):
        n = self.u32(o)
        return [self.i32(o + 4 + i * 4) for i in range(n)]

    def chunk_list(self, name):
        start, _ = self.chunks[name]
        return self.ptr_list(start)

    # --- general info -----------------------------------------------------
    def gen8(self):
        g = self.chunks['GEN8'][0]
        return {
            'name': self.str(self.u32(g + 0x28)),
            'bytecode': self.bytecode,
            'width': self.u32(g + 0x3c),
            'height': self.u32(g + 0x40),
        }

    # --- textures ---------------------------------------------------------
    def textures(self):
        """TXTR entries (2022.9 layout): scaled, mips, length, w, h, index, blob."""
        out = []
        for p in self.chunk_list('TXTR'):
            out.append({
                'length': self.u32(p + 8),
                'width': self.u32(p + 12),
                'height': self.u32(p + 16),
                'blob': self.u32(p + 24),
            })
        return out

    def texture_blob(self, tex):
        return self.d[tex['blob']:tex['blob'] + tex['length']]

    def tpag(self):
        """Texture page items: where each sprite frame lives on a page."""
        out = {}
        for p in self.chunk_list('TPAG'):
            v = struct.unpack_from('<11H', self.d, p)
            out[p] = {
                'src': v[0:4], 'target': v[4:8], 'bound': v[8:10], 'page': v[10],
            }
        return out

    # --- sprites ----------------------------------------------------------
    def sprites(self):
        out = []
        for p in self.chunk_list('SPRT'):
            spr = {
                'name': self.str(self.u32(p)),
                'width': self.u32(p + 4),
                'height': self.u32(p + 8),
                'origin': (self.i32(p + 0x30), self.i32(p + 0x34)),
            }
            o = p + 0x38
            frames = []
            if self.i32(o) == -1:
                ver = self.u32(o + 4)
                stype = self.u32(o + 8)
                o += 12
                if ver >= 2:
                    spr['speed'] = self.f32(o)
                    spr['speed_type'] = self.u32(o + 4)
                    o += 8
                if ver >= 3:
                    o += 8
                spr['type'] = stype
                if stype == 0:
                    frames = self.ptr_list(o)
            else:
                frames = self.ptr_list(o)
            spr['frames'] = frames
            out.append(spr)
        return out

    def backgrounds(self):
        """BGND entries (tilesets in GMS2). Only name and texture item matter here."""
        out = []
        for p in self.chunk_list('BGND'):
            out.append({
                'name': self.str(self.u32(p)),
                'tpag': self.u32(p + 0x10),
            })
        return out

    # --- texture groups ---------------------------------------------------
    def texture_groups(self):
        """TGIN (2022.9 layout): name, directory, extension, load type, then id lists."""
        start, _ = self.chunks['TGIN']
        ver = self.u32(start)
        out = []
        for p in self.ptr_list(start + 4):
            o = p + 4
            if ver >= 1 and self.bytecode >= 17:
                o += 12  # directory, extension, load type
            lists = [self.id_list(self.u32(o + i * 4)) for i in range(5)]
            out.append({
                'name': self.str(self.u32(p)),
                'pages': lists[0], 'sprites': lists[1], 'spine': lists[2],
                'fonts': lists[3], 'tilesets': lists[4],
            })
        return out

    # --- objects ----------------------------------------------------------
    def objects(self):
        out = []
        for p in self.chunk_list('OBJT'):
            out.append({
                'name': self.str(self.u32(p)),
                'sprite': self.i32(p + 4),
                'parent': self.i32(p + 0x1c),
                'mask': self.i32(p + 0x20),
            })
        return out

    # --- code -------------------------------------------------------------
    def code_entries(self):
        out = []
        for p in self.chunk_list('CODE'):
            out.append({'name': self.str(self.u32(p)), 'length': self.u32(p + 4)})
        return out


if __name__ == '__main__':
    gm = GMData(sys.argv[1])
    print(gm.gen8())
    for name, (o, sz) in gm.chunks.items():
        print(f'  {name} {sz:>10}')
