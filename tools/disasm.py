"""Disassembler for GameMaker bytecode 17, used to check the runtime's decoding.

usage: python disasm.py <data.win> <code entry name> [more names...]
"""
import struct
import sys

from gmdata import GMData

TYPES = {0: 'd', 1: 'f', 2: 'i', 3: 'l', 4: 'b', 5: 'v', 6: 's', 15: 'e'}
CMP = {1: 'LT', 2: 'LE', 3: 'EQ', 4: 'NEQ', 5: 'GE', 6: 'GT'}
OPS = {
    0x07: 'conv', 0x08: 'mul', 0x09: 'div', 0x0A: 'rem', 0x0B: 'mod', 0x0C: 'add',
    0x0D: 'sub', 0x0E: 'and', 0x0F: 'or', 0x10: 'xor', 0x11: 'neg', 0x12: 'not',
    0x13: 'shl', 0x14: 'shr', 0x15: 'cmp', 0x45: 'pop', 0x84: 'pushi', 0x86: 'dup',
    0x9C: 'ret', 0x9D: 'exit', 0x9E: 'popz', 0xB6: 'b', 0xB7: 'bt', 0xB8: 'bf',
    0xBA: 'pushenv', 0xBB: 'popenv', 0xC0: 'push', 0xC1: 'pushloc', 0xC2: 'pushglb',
    0xC3: 'pushbltn', 0xD9: 'call', 0x99: 'callv', 0xFF: 'break',
}
BREAKS = {-1: 'chkindex', -2: 'pushaf', -3: 'popaf', -4: 'pushac', -5: 'setowner',
          -6: 'isstaticok', -7: 'setstatic', -8: 'savearef', -9: 'restorearef',
          -10: 'isnullish', -11: 'pushref'}
VARTYPE = {0x00: 'array', 0x80: 'stacktop', 0xA0: '', 0xE0: 'instance',
           0x10: 'arraypushaf', 0x90: 'arraypopaf'}


class Refs:
    """Follows the reference chains in VARI/FUNC so each operand gets its name."""

    def __init__(self, gm):
        self.var_at = {}
        self.func_at = {}
        st, size = gm.chunks['VARI']
        o = st + 12
        while o + 20 <= st + size:  # chunk ends with padding
            name = gm.str(gm.u32(o))
            inst, vid, occ, addr = gm.i32(o + 4), gm.i32(o + 8), gm.u32(o + 12), gm.u32(o + 16)
            for _ in range(occ):
                self.var_at[addr + 4] = (name, inst, vid)
                addr += gm.u32(addr + 4) & 0x07FFFFFF
            o += 20
        st, _ = gm.chunks['FUNC']
        for i in range(gm.u32(st)):
            o = st + 4 + i * 12
            name, occ, addr = gm.str(gm.u32(o)), gm.u32(o + 4), gm.u32(o + 8)
            # FUNC addresses point at the call's operand word, not the instruction.
            for _ in range(occ):
                self.func_at[addr] = name
                addr += gm.u32(addr) & 0x07FFFFFF


def inst_name(v):
    names = {-1: 'self', -2: 'other', -3: 'all', -4: 'noone', -5: 'global',
             -6: 'builtin', -7: 'local', -9: 'stacktop', -15: 'arg', -16: 'static'}
    return names.get(v, str(v))


def disasm(gm, refs, start, end, strings):
    o = start
    while o < end:
        w = gm.u32(o)
        op = w >> 24
        t1, t2 = TYPES.get((w >> 16) & 0xF, '?'), TYPES.get((w >> 20) & 0xF, '?')
        lo = struct.unpack('<h', struct.pack('<H', w & 0xFFFF))[0]
        name = OPS.get(op, f'op{op:02x}')
        line = f'{o - start:6x}: {name}'
        size = 4
        if op in (0xB6, 0xB7, 0xB8, 0xBA, 0xBB):
            off = w & 0x7FFFFF
            if off & 0x400000:
                off -= 0x800000
            line += f' {o - start + off * 4:x}' if off != -0x100000 else ' <drop>'
        elif op == 0x15:
            line += f'.{t1}.{t2} {CMP.get((w >> 8) & 0xFF)}'
        elif op in (0x07, 0x08, 0x09, 0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F, 0x10, 0x13, 0x14):
            line += f'.{t1}.{t2}'
        elif op in (0x11, 0x12, 0x9C, 0x9D, 0x9E):
            line += f'.{t1}'
        elif op == 0x86:
            line += f'.{t1} {w & 0xFF} {(w >> 8) & 0xFF}'
        elif op == 0x84:
            line += f'.{t1} {lo}'
        elif op in (0xC0, 0xC1, 0xC2, 0xC3, 0x45):
            line += f'.{t1}' + (f'.{t2}' if op == 0x45 else '')
            ty = (w >> 16) & 0xF
            if op == 0x45 and t1 == 'e':
                line += f' swap {w & 0xFFFF}'
            elif ty == 5 or op == 0x45:
                ref = gm.u32(o + 4)
                nm = refs.var_at.get(o + 4, ('?',))[0]
                vt = VARTYPE.get((ref >> 24) & 0xF8, hex(ref >> 24))
                line += f' [{vt}]{inst_name(lo)}.{nm}'
                size = 8
            elif ty == 2:
                fn = refs.func_at.get(o + 4)
                line += f' {fn}' if fn else f' {gm.i32(o + 4)}'
                size = 8
            elif ty == 0:
                line += f' {struct.unpack_from("<d", gm.d, o + 4)[0]}'; size = 12
            elif ty == 3:
                line += f' {struct.unpack_from("<q", gm.d, o + 4)[0]}'; size = 12
            elif ty == 4:
                line += f' {gm.u32(o + 4)}'; size = 8
            elif ty == 1:
                line += f' {gm.f32(o + 4)}'; size = 8
            elif ty == 6:
                line += f' "{strings[gm.u32(o + 4)][:40]}"'; size = 8
            elif ty == 15:
                line += f' {lo}'
        elif op == 0xD9:
            line += f'.{t1} {refs.func_at.get(o + 4, "?")} argc={w & 0xFFFF}'
            size = 8
        elif op == 0x99:
            line += f'.{t1} argc={w & 0xFFFF}'
        elif op == 0xFF:
            line += f'.{t1} {BREAKS.get(lo, lo)}'
            if lo == -11:
                size = 8
        print(line)
        o += size


def main():
    gm = GMData(sys.argv[1])
    refs = Refs(gm)
    strings = [gm.str(p + 4) for p in gm.chunk_list('STRG')]
    st, _ = gm.chunks['CODE']
    entries = {}
    for p in gm.ptr_list(st):
        entries[gm.str(gm.u32(p))] = p
    names = sys.argv[2:]
    if names[:1] == ['--grep']:
        # list code entries whose disassembly mentions the pattern
        import contextlib, io
        pat = names[1]
        for name, p in entries.items():
            length, off = gm.u32(p + 4), gm.u32(p + 16)
            if length == 0:
                continue
            blob = p + 12 + gm.i32(p + 12)
            buf = io.StringIO()
            with contextlib.redirect_stdout(buf):
                disasm(gm, refs, blob + off, blob + length, strings)
            hits = [l for l in buf.getvalue().splitlines() if pat in l]
            if hits:
                print(f'{name}: {len(hits)}')
        return
    for name in names:
        p = entries[name]
        length, off = gm.u32(p + 4), gm.u32(p + 16)
        blob = p + 12 + gm.i32(p + 12)
        print(f'== {name} locals={gm.u16(p + 8)} args={gm.u16(p + 10)} off={off}')
        disasm(gm, refs, blob + off, blob + length, strings)


if __name__ == '__main__':
    main()
