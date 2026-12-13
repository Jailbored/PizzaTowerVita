"""Reader for the FMOD Studio 2.02 banks Pizza Tower ships (bank format 0x8e).

Parses the RIFF object lists into plain Python objects. Field meanings are in notes/fmod_banks.md;
anything not understood yet is kept raw so the converter can pass it on later.
"""
import struct

U16 = struct.Struct('<H')
U32 = struct.Struct('<I')
F32 = struct.Struct('<f')


class R:
    """Little-endian reader over a bytes body."""

    def __init__(self, b, o=0):
        self.b, self.o = b, o

    def u8(self):
        v = self.b[self.o]; self.o += 1; return v

    def u16(self):
        v = U16.unpack_from(self.b, self.o)[0]; self.o += 2; return v

    def u32(self):
        v = U32.unpack_from(self.b, self.o)[0]; self.o += 4; return v

    def i32(self):
        v = struct.unpack_from('<i', self.b, self.o)[0]; self.o += 4; return v

    def f32(self):
        v = F32.unpack_from(self.b, self.o)[0]; self.o += 4; return v

    def guid(self):
        v = self.b[self.o:self.o + 16]; self.o += 16; return v

    def raw(self, n):
        v = self.b[self.o:self.o + n]; self.o += n; return v

    def left(self):
        return len(self.b) - self.o

    def array(self):
        """FMOD's array encoding: list of element bodies (bytes)."""
        v = self.u16()
        n = v >> 1
        out = []
        if v & 1:
            if n:
                size = self.u16()
                for _ in range(n):
                    out.append(self.raw(size))
        else:
            for _ in range(n):
                size = self.u16()
                out.append(self.raw(size))
        return out


def walk(d, off, end):
    """RIFF chunk tree: list of (id, body bytes or children list)."""
    out = []
    while off + 8 <= end:
        cid = d[off:off + 4].decode('latin-1')
        size = U32.unpack_from(d, off + 4)[0]
        body = off + 8
        if cid in ('RIFF', 'LIST'):
            kind = d[body:body + 4].decode('latin-1')
            out.append((kind, walk(d, body + 4, body + size)))
        else:
            out.append((cid, (body, size)))
        off = body + size + (size & 1)
    return out


class Bank:
    def __init__(self, path):
        self.path = path
        self.d = open(path, 'rb').read()
        tree = walk(self.d, 0, len(self.d))
        fev = tree[0][1]
        self.lists = {}
        self.plain = {}
        for cid, v in fev:
            if cid == 'PROJ':
                for cid2, v2 in v:
                    if isinstance(v2, list):
                        self.lists[cid2] = v2
                    else:
                        self.plain[cid2] = self.body(v2)

    def body(self, v):
        off, size = v
        return self.d[off:off + size]

    def objects(self, list_id, kind):
        """Each LIST:kind object under LIST:list_id as dict of chunk id -> body (PRPS kept as list)."""
        out = []
        for cid, v in self.lists.get(list_id, []):
            if cid != kind or not isinstance(v, list):
                continue
            o = {}
            for cid2, v2 in v:
                if isinstance(v2, list):
                    o.setdefault(cid2, []).append(v2)
                else:
                    o.setdefault(cid2, []).append(self.body(v2))
            out.append(o)
        return out

    def plain_chunks(self, list_id, cid):
        return [self.body(v) for c, v in self.lists.get(list_id, []) if c == cid and not isinstance(v, list)]

    def props(self, o):
        """PROP chunks of an object: list of (property id, type, body after the 8-byte head)."""
        out = []
        for prps in o.get('PRPS', []):
            for cid, v in prps:
                if cid == 'PROP':
                    b = self.body(v)
                    pid, ptype = struct.unpack_from('<II', b, 0)
                    out.append((pid, ptype, b[8:]))
        return out


# ---------------------------------------------------------------- object models

class Obj:
    def __repr__(self):
        return '%s(%s)' % (type(self).__name__, ', '.join('%s=%r' % kv for kv in self.__dict__.items()
                                                       if not kv[0].startswith('_')))


def guids_in(b):
    """All 16-byte windows; used to find references when a layout is not decoded."""
    return [b[i:i + 16] for i in range(0, len(b) - 15)]


def parse_banks(paths):
    """Returns a dict of tables keyed by GUID."""
    T = dict(event={}, timeline={}, wait={}, muit={}, slni={}, evit={}, param={}, pmlo={}, bus={},
             effect={}, ctrl={}, curve={}, map={}, modu={}, wav={}, tran={})
    banks = []
    for p in paths:
        bk = Bank(p)
        banks.append(bk)
        bk_name = p.replace('\\', '/').split('/')[-1]

        for o in bk.objects('EVTS', 'EVNT'):
            r = R(o['EVTB'][0])
            e = Obj()
            e.guid = r.guid(); r.raw(16)
            e.timeline = r.guid(); e.ibus = r.guid(); e.mbus = r.guid()
            e.max_instances = r.i32()
            e._rest = o['EVTB'][0][r.o:]
            # PMLO GUIDs and GBUS GUIDs: collected by type later
            e.refs = guids_in(e._rest)
            e.bank = bk_name
            T['event'][e.guid] = e

        for o in bk.objects('TLNS', 'TMLN'):
            r = R(o['TLNB'][0])
            t = Obj()
            t.guid = r.guid()
            t._a0 = r.array()
            t.instruments = []
            for el in r.array():
                q = R(el)
                t.instruments.append((q.guid(), q.u32(), q.u32()))
            t._a2 = r.array()
            t.markers = []
            for el in r.array():
                q = R(el)
                g = q.guid(); pos = q.u32(); ln = q.u16(); name = q.raw(ln).decode('latin-1'); length = q.u32()
                t.markers.append((g, pos, name, length))
            t._a4 = r.array() if r.left() >= 2 else []
            t._tail = o['TLNB'][0][r.o:]
            t.transitions = []
            for trns in o.get('TRNS', []):
                for cid, v in trns:
                    if cid == 'TRAN':
                        tr = parse_tran(bk, v)
                        t.transitions.append(tr.guid)
                        T['tran'][tr.guid] = tr
            t.ctro = [x for x in o.get('CTRO', [])]
            T['timeline'][t.guid] = t

        def inst_common(o, x):
            b = o['INST'][0]
            r = R(b)
            x.owner = r.guid()
            x.volume = r.f32()
            x.pitch = r.f32()
            x.i24 = r.i32()
            x._inst = b
            x.bus = b[86:102]
            x.f102 = U32.unpack_from(b, 102)[0]
            x.f110 = U32.unpack_from(b, 110)[0]
            x.f114 = U32.unpack_from(b, 114)[0]
            x.f118 = F32.unpack_from(b, 118)[0]
            x.props = bk.props(o)

        for o in bk.objects('WAIS', 'WAIT'):
            r = R(o['WAIB'][0])
            x = Obj()
            x.kind = 'wave'
            x.guid = r.guid(); x.wav = r.guid()
            x._waib = o['WAIB'][0][32:]
            inst_common(o, x)
            T['wait'][x.guid] = x

        for o in bk.objects('MUIS', 'MUIT'):
            x = Obj()
            x.kind = 'multi'
            x.guid = o['MUIB'][0][:16]
            r = R(o['PLST'][0])
            x.mode = r.u32(); x.mode2 = r.u32()
            x.entries = []
            for el in r.array():
                q = R(el)
                x.entries.append((q.guid(), q.f32()))
            inst_common(o, x)
            T['muit'][x.guid] = x

        for kind, lid, oid in (('silence', 'SLNS', 'SLNI'), ('event', 'EVIS', 'EVIT')):
            for o in bk.objects(lid, oid):
                x = Obj()
                x.kind = kind
                first = [k for k in o if k not in ('INST', 'PRPS')][0]
                x.guid = o[first][0][:16]
                x._body = o[first][0][16:]
                inst_common(o, x)
                T['slni' if kind == 'silence' else 'evit'][x.guid] = x

        for o in bk.objects('PRMS', 'PARM'):
            b = o['PRMB'][0]
            r = R(b)
            p = Obj()
            p.guid = r.guid()
            p.flags = r.u32(); p.f20 = r.u32()
            ln = r.u16()
            p.name = r.raw(ln).rstrip(b'\0').decode('latin-1')
            p.min = r.f32(); p.max = r.f32(); p.default = r.f32()
            p._rest = b[r.o:]
            T['param'][p.guid] = p

        for o in bk.objects('PMLS', 'PMLO'):
            r = R(o['PMLB'][0])
            pl = Obj()
            pl.guid = r.guid(); pl.param = r.guid(); pl._rest = o['PMLB'][0][32:]
            pl.ctrls = []
            for c in o.get('CTRO', []):
                pl.ctrls += [el for el in R(c).array()]
            T['pmlo'][pl.guid] = pl

        for lid, oid, hid in (('GBSS', 'GBUS', 'GBSB'), ('MBSS', 'MBUS', 'MBSB'), ('IBSS', 'IBUS', 'IBSB'),
                              ('RBSS', 'RBUS', 'RBSB')):
            for o in bk.objects(lid, oid):
                hb = o[hid][0]
                bu = Obj()
                bu.kind = oid
                bu.guid = hb[:16]
                bu.parent = hb[18:34] if oid != 'MBUS' and oid != 'RBUS' else None
                bb = o['BUS '][0]
                r = R(bb)
                bu.f0 = r.u32(); bu.f4 = r.u32()
                bu._a0 = r.array()
                bu.effects = r.array()
                bu.f_tag = r.u16()
                bu.volume = r.f32()
                bu._rest = bb[r.o:]
                bu.props = bk.props(o)
                T['bus'][bu.guid] = bu

        for o in bk.objects('BEFX', 'BEFF'):
            b = o['BEFB'][0]
            ef = Obj()
            ef.guid = b[:16]
            ef.type = U32.unpack_from(b, 16)[0]
            ef.flag = b[20] if len(b) > 20 else 0
            ef.params = o['PMEF'][0] if 'PMEF' in o else b''
            ef.props = bk.props(o)
            T['effect'][ef.guid] = ef

        for b in bk.plain_chunks('CTRS', 'CTRL'):
            c = Obj()
            c.guid = b[:16]; c.target = b[16:32]; c.curve = b[32:48]; c.f48 = U32.unpack_from(b, 48)[0]
            T['ctrl'][c.guid] = c

        for b in bk.plain_chunks('CRVS', 'CURV'):
            r = R(b)
            cv = Obj()
            cv.guid = r.guid(); cv.ctrl = r.guid()
            cv.type = r.u16(); es = r.u16()
            cv.points = []
            while r.left() >= es:
                q = R(r.raw(es))
                cv.points.append((q.f32(), q.f32(), q.f32(), q.f32()))
            T['curve'][cv.guid] = cv

        for b in bk.plain_chunks('MPGS', 'MAP '):
            r = R(b)
            m = Obj()
            m.guid = r.guid()
            m.points = [struct.unpack('<ff', el) for el in r.array()]
            T['map'][m.guid] = m

        for o in bk.objects('MODS', 'MODU'):
            b = o['MODB'][0]
            r = R(b)
            md = Obj()
            md.guid = r.guid(); md.f16 = r.u16(); md.target = r.guid()
            md.prop = r.u32(); md.kind = r.u32(); md.a = r.f32(); md.amount = r.f32()
            md._rest = b[r.o:]
            md.props = bk.props(o)
            T['modu'][md.guid] = md

        snd_index = 0
        for b in bk.plain_chunks('WAVS', 'WAV '):
            w = Obj()
            w.guid = b[:16]
            w.bank = bk_name
            w.subsound = U16.unpack_from(b, 22)[0]
            w._raw = b[16:]
            T['wav'][w.guid] = w
    T['_banks'] = banks
    return T


def dsp_params(b):
    """PMEF: u32 count, then per parameter u32 type and value: 0 float, 1 int, 2 bool (u8),
    3 data (u16 length + bytes). Returns a list of values (data as bytes)."""
    r = R(b)
    n = r.u32()
    out = []
    for _ in range(n):
        t = r.u32()
        if t == 0:
            out.append(r.f32())
        elif t == 1:
            out.append(r.i32())
        elif t == 2:
            out.append(bool(r.u8()))
        elif t == 3:
            out.append(r.raw(r.u16()))
        else:
            raise ValueError('dsp param type %d' % t)
    if r.left() != 1:  # one trailing byte after the list
        raise ValueError('dsp params: %d bytes left' % r.left())
    return out


def parse_tran(bk, v):
    tr = Obj()
    trnb = trtl = None
    for cid, vv in v:
        if cid == 'TRNB':
            trnb = bk.body(vv)
        elif cid == 'TRTL':
            trtl = bk.body(vv)
    r = R(trnb)
    tr.guid = r.guid(); tr.dest = r.guid(); tr.a = r.u32(); tr.b = r.u32()
    nb = r.u32()
    tr._cond = r.raw(nb)
    cond = R(tr._cond)
    # token list: 0x11 = parameter test (GUID, u32 flags, f32 lo, f32 hi); 0x1002 / 0x1102 = and / or
    # with the next test; 0x30 closes it. Kept as (op, param GUID, lo, hi), op None for the first.
    tr.conditions = []
    op = None
    while cond.left() >= 4:
        tok = cond.u32()
        if tok == 0x11:
            pg = cond.guid(); f = cond.u32(); lo = cond.f32(); hi = cond.f32()
            tr.conditions.append((op, pg, lo, hi, f))
            op = None
        elif tok & 0xFF == 0x02:
            op = 'or' if (tok >> 8) & 0xFF == 0x11 else 'and'
        elif tok == 0x30:
            pass
        else:
            raise ValueError('condition token %x' % tok)
    tr._cond_rest = b''
    tr.f0 = r.u32(); tr.f1 = r.u32(); tr.probability = r.f32(); tr.flags = r.u32()
    tr._rest = trnb[r.o:]
    tr.fade = 0
    tr._trtl = trtl or b''
    if trtl and len(trtl) >= 4:
        tr.fade = U32.unpack_from(trtl, 0)[0]
    return tr


def fsb_info(bank_bytes):
    """(fsb offset, list of subsound dicts) for the FSB5 inside a bank's SND chunk."""
    i = bank_bytes.find(b'FSB5')
    ver, ns, sh, nm, dat, mode = struct.unpack_from('<IIIIII', bank_bytes, i + 4)
    hdr = 60 if ver == 1 else 64
    p = i + hdr
    subs = []
    for k in range(ns):
        v = struct.unpack_from('<Q', bank_bytes, p)[0]
        p += 8
        nc = v & 1
        s = dict(channels=((v >> 5) & 1) + 1, offset=((v >> 6) & 0xFFFFFFF) * 16,
                 frames=(v >> 34) & 0x3FFFFFFF, freq=(v >> 1) & 0xF, chunks={})
        while nc:
            cv = struct.unpack_from('<I', bank_bytes, p)[0]
            nc = cv & 1
            ln = (cv >> 1) & 0xFFFFFF
            s['chunks'][(cv >> 25) & 0x7F] = bank_bytes[p + 4:p + 4 + ln]
            p += 4 + ln
        subs.append(s)
    data0 = i + hdr + sh + nm
    for k, s in enumerate(subs):
        end = subs[k + 1]['offset'] if k + 1 < ns else dat
        s['start'] = data0 + s['offset']
        s['size'] = end - s['offset']
    return i, subs
