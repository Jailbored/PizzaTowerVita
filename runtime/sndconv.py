"""Builds the sound pack (pt.snd) from the game's FMOD Studio banks.

usage: python runtime/sndconv.py "Pizza Tower" [--vgmstream path/to/vgmstream-cli.exe] [--out file]

- Event paths, flags and parameter descriptions come from the game's own fmodstudio.dll (PC only).
- Sound data stays as FMOD stored it (Vorbis packets, 48 kHz); the runtime decodes it with
  stb_vorbis. FMOD keeps the Vorbis setup headers out of the banks; they are read (as data, the
  program is not run) from vgmstream's table and checked by CRC32. They are cached in
  out/sound/vorbis_setups.bin so later runs need no --vgmstream.
- Everything else (timelines, instruments, transitions, buses, automation, effects) is flattened
  into fixed-size records; see notes/fmod_banks.md and runtime/src/audio.c for the layout.
"""
import ctypes
import json
import os
import struct
import sys
import zlib

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import fmodbank as F

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CACHE = os.path.join(ROOT, 'out', 'sound', 'vorbis_setups.bin')
VERSION = 1
SEEK_STEP = 4096          # samples between seek points
RESIDENT_MAX = 256 * 1024  # sounds up to this many bytes (16 MB in all) live in memory, the rest stream

# ---------------------------------------------------------------- vorbis setup headers

def setups_from_vgmstream(exe, crcs):
    d = open(exe, 'rb').read()
    pe = struct.unpack_from('<I', d, 0x3c)[0]
    ns = struct.unpack_from('<H', d, pe + 6)[0]
    opt = struct.unpack_from('<H', d, pe + 20)[0]
    ib = struct.unpack_from('<Q', d, pe + 24 + 24)[0]
    secs = []
    for s in range(ns):
        o = pe + 24 + opt + 40 * s
        vs, va, rs, ra = struct.unpack_from('<IIII', d, o + 8)
        secs.append((va, max(vs, rs), ra))

    def off(vaddr):
        rva = vaddr - ib
        for va, sz, ra in secs:
            if va <= rva < va + sz:
                return rva - va + ra
        return None
    out = {}
    for c in crcs:
        i = d.find(struct.pack('<I', c))
        while i >= 0:
            crc, size, ptr = struct.unpack_from('<IIQ', d, i)
            o = off(ptr)
            if o is not None and size < 65536:
                blob = d[o:o + size]
                if zlib.crc32(blob) == c:
                    out[c] = blob
                    break
            i = d.find(struct.pack('<I', c), i + 1)
    return out


def load_setups(crcs, vgm):
    have = {}
    if os.path.exists(CACHE):
        d = open(CACHE, 'rb').read()
        o = 0
        while o + 8 <= len(d):
            crc, ln = struct.unpack_from('<II', d, o)
            have[crc] = d[o + 8:o + 8 + ln]
            o += 8 + ln
    missing = [c for c in crcs if c not in have]
    if missing:
        if not vgm:
            sys.exit('need the Vorbis setup headers %s: pass --vgmstream <vgmstream-cli.exe>' %
                     ', '.join('%08x' % c for c in missing))
        got = setups_from_vgmstream(vgm, missing)
        for c in missing:
            if c not in got:
                sys.exit('setup %08x not found in %s' % (c, vgm))
        have.update(got)
        os.makedirs(os.path.dirname(CACHE), exist_ok=True)
        with open(CACHE, 'wb') as f:
            for c, b in sorted(have.items()):
                f.write(struct.pack('<II', c, len(b)) + b)
    return {c: have[c] for c in crcs}


def mode_flags(setup):
    """Block flag of each Vorbis mode, read backwards from the end of the setup header."""
    bits = []
    for byte in setup:
        for i in range(8):
            bits.append((byte >> i) & 1)
    end = max(i for i, v in enumerate(bits) if v)

    def rd(pos, n):
        v = 0
        for i in range(n):
            v |= bits[pos + i] << i
        return v
    for count in range(64, 0, -1):
        start = end - count * 41 - 6
        if start < 0 or rd(start, 6) + 1 != count:
            continue
        flags = []
        for m in range(count):
            p = start + 6 + m * 41
            if rd(p + 1, 16) or rd(p + 17, 16):
                break
            flags.append(rd(p, 1))
        else:
            return flags
    raise ValueError('Vorbis mode table not found')

# ---------------------------------------------------------------- FMOD Studio (event list)

class GUID(ctypes.Structure):
    _fields_ = [('d', ctypes.c_ubyte * 16)]


class PARAMID(ctypes.Structure):
    _fields_ = [('a', ctypes.c_uint32), ('b', ctypes.c_uint32)]


class PARAMDESC(ctypes.Structure):
    _fields_ = [('name', ctypes.c_char_p), ('id', PARAMID), ('minimum', ctypes.c_float),
                ('maximum', ctypes.c_float), ('defaultvalue', ctypes.c_float), ('type', ctypes.c_int),
                ('flags', ctypes.c_uint), ('guid', GUID)]


def studio_info(game):
    os.add_dll_directory(game)
    core = ctypes.WinDLL(os.path.join(game, 'fmod.dll'))
    st = ctypes.WinDLL(os.path.join(game, 'fmodstudio.dll'))
    V = ctypes.c_void_p
    s = V()
    for v in range(0x00020200, 0x00020300):
        if st.FMOD_Studio_System_Create(ctypes.byref(s), ctypes.c_uint(v)) == 0:
            break
    else:
        sys.exit('fmodstudio.dll: no matching version')
    c = V()
    st.FMOD_Studio_System_GetCoreSystem(s, ctypes.byref(c))
    core.FMOD_System_SetOutput(c, ctypes.c_int(4))   # NOSOUND_NRT
    if st.FMOD_Studio_System_Initialize(s, 64, 0, 0, None):
        sys.exit('fmodstudio.dll: init failed')
    banks = []
    for b in ('Master.bank', 'Master.strings.bank', 'sfx.bank', 'music.bank'):
        bk = V()
        r = st.FMOD_Studio_System_LoadBankFile(s, os.path.join(game, 'sound', 'Desktop', b).encode(), 0,
                                               ctypes.byref(bk))
        if r:
            sys.exit('cannot load %s (%d)' % (b, r))
        banks.append(bk)
    buf = ctypes.create_string_buffer(512)
    n = ctypes.c_int()
    events = {}
    for bk in banks:
        cnt = ctypes.c_int()
        st.FMOD_Studio_Bank_GetEventCount(bk, ctypes.byref(cnt))
        arr = (V * max(cnt.value, 1))()
        got = ctypes.c_int()
        st.FMOD_Studio_Bank_GetEventList(bk, arr, cnt.value, ctypes.byref(got))
        for i in range(got.value):
            e = V(arr[i])
            g = GUID()
            st.FMOD_Studio_EventDescription_GetID(e, ctypes.byref(g))
            st.FMOD_Studio_EventDescription_GetPath(e, buf, 512, ctypes.byref(n))
            L, one, d3 = ctypes.c_int(), ctypes.c_int(), ctypes.c_int()
            st.FMOD_Studio_EventDescription_GetLength(e, ctypes.byref(L))
            st.FMOD_Studio_EventDescription_IsOneshot(e, ctypes.byref(one))
            st.FMOD_Studio_EventDescription_Is3D(e, ctypes.byref(d3))
            pc = ctypes.c_int()
            st.FMOD_Studio_EventDescription_GetParameterDescriptionCount(e, ctypes.byref(pc))
            params = []
            for k in range(pc.value):
                pd = PARAMDESC()
                st.FMOD_Studio_EventDescription_GetParameterDescriptionByIndex(e, k, ctypes.byref(pd))
                params.append(dict(name=pd.name.decode(), min=pd.minimum, max=pd.maximum,
                                   default=pd.defaultvalue, flags=pd.flags, guid=bytes(pd.guid.d)))
            events[bytes(g.d)] = dict(path=buf.value.decode(), length=L.value, oneshot=one.value,
                                      is3d=d3.value, params=params)
    gp = ctypes.c_int()
    st.FMOD_Studio_System_GetParameterDescriptionCount(s, ctypes.byref(gp))
    arr = (PARAMDESC * max(gp.value, 1))()
    got = ctypes.c_int()
    st.FMOD_Studio_System_GetParameterDescriptionList(s, arr, gp.value, ctypes.byref(got))
    gparams = [dict(name=arr[k].name.decode(), min=arr[k].minimum, max=arr[k].maximum,
                    default=arr[k].defaultvalue, flags=arr[k].flags, guid=bytes(arr[k].guid.d))
               for k in range(got.value)]
    st.FMOD_Studio_System_Release(s)
    return events, gparams

# ---------------------------------------------------------------- pack writer

class Table:
    def __init__(self, fmt):
        self.fmt = struct.Struct('<' + fmt)
        self.rows = []

    def add(self, *v):
        self.rows.append(v)
        return len(self.rows) - 1

    def bytes(self):
        return b''.join(self.fmt.pack(*r) for r in self.rows)


def f2u(x):
    return struct.unpack('<I', struct.pack('<f', x))[0]


def main():
    args = sys.argv[1:]
    game = os.path.abspath(args[0])
    vgm = None
    out = os.path.join(game, 'pt.snd')
    if '--vgmstream' in args:
        vgm = args[args.index('--vgmstream') + 1]
    if '--out' in args:
        out = args[args.index('--out') + 1]
    sd = os.path.join(game, 'sound', 'Desktop')
    T = F.parse_banks([os.path.join(sd, b) for b in ('Master.bank', 'sfx.bank', 'music.bank')])
    sinfo, gparams = studio_info(game)

    strings = bytearray()
    str_at = {}

    def s_off(s):
        if s not in str_at:
            str_at[s] = len(strings)
            strings.extend(s.encode('utf-8') + b'\0')
        return str_at[s]

    pool = []

    def p_list(vals):
        first = len(pool)
        pool.extend(vals)
        return first, len(vals)

    # ---- waves
    fsbs = {}
    for bk in T['_banks']:
        name = os.path.basename(bk.path)
        if bk.d.find(b'FSB5') >= 0:
            fsbs[name] = (bk.d, F.fsb_info(bk.d)[1])
    crcs = sorted({struct.unpack_from('<I', s['chunks'][11], 0)[0]
                   for _, subs in fsbs.values() for s in subs if 11 in s['chunks']})
    setups = load_setups(crcs, vgm)
    setup_idx = {c: i for i, c in enumerate(crcs)}
    flags_of = {c: mode_flags(setups[c]) for c in crcs}

    waves = Table('IIIIIIII')   # channels, setup, frames, data_off, data_len, seek_first, seek_n, flags
    seeks = Table('II')         # samples before the packet, byte offset of the packet
    data = bytearray()
    wave_idx = {}
    wave_frames = {}
    blobs = []
    for wg, w in sorted(T['wav'].items(), key=lambda kv: (kv[1].bank, kv[1].subsound)):
        bdata, subs = fsbs[w.bank]
        s = subs[w.subsound]
        crc = struct.unpack_from('<I', s['chunks'][11], 0)[0]
        fl = flags_of[crc]
        mb = (len(fl) - 1).bit_length()
        blob = bdata[s['start']:s['start'] + s['size']]
        # walk packets: granule after each, keep a seek point every SEEK_STEP samples
        q, gran, prev, nxt = 0, 0, None, 0
        seek_first = len(seeks.rows)
        # seek point = (granule after packet p, offset of p): a fresh decoder started at p uses p
        # only to prime the overlap, and its output begins at that granule
        while q + 2 <= len(blob):
            ln = struct.unpack_from('<H', blob, q)[0]
            if not ln:
                break
            m = (blob[q + 2] >> 1) & ((1 << mb) - 1)
            cur = 2048 if fl[m] else 256
            if prev is not None:
                gran += prev // 4 + cur // 4
            prev = cur
            if gran >= nxt:
                seeks.add(gran, q)
                nxt = gran + SEEK_STEP
            q += 2 + ln
        blob = blob[:q]
        if s['freq'] != 9:
            sys.exit('sound %s/%d is not 48 kHz' % (w.bank, w.subsound))
        resident = 1 if len(blob) <= RESIDENT_MAX else 0
        wave_frames[wg] = s['frames']
        wave_idx[wg] = waves.add(s['channels'], setup_idx[crc], s['frames'], 0, len(blob), seek_first,
                                 len(seeks.rows) - seek_first, resident)
        blobs.append(blob)
    resident_bytes = 0
    for res in (1, 0):
        for i, row in enumerate(waves.rows):
            if row[7] != res:
                continue
            row = list(row)
            row[3] = len(data)
            waves.rows[i] = tuple(row)
            data.extend(blobs[i])
            while len(data) % 16:
                data.append(0)
        if res:
            resident_bytes = len(data)

    # ---- parameters
    params = Table('IfffI')     # name, min, max, default, flags (FMOD's; 4 = global)
    pseek = []                  # seek speed per parameter (units/s; 0 = none), the PSEK section
    par_idx = {}
    gp_by_guid = {p['guid']: p for p in gparams}
    for pg, p in sorted(T['param'].items(), key=lambda kv: kv[1].name):
        g = gp_by_guid.get(pg)
        flags = g['flags'] if g else 0
        par_idx[pg] = params.add(s_off(p.name), p.min, p.max, g['default'] if g else p.default, flags)
        pseek.append(struct.unpack_from('<f', p._rest, 4)[0] if len(p._rest) >= 8 else 0.0)
    # local parameters only known through events: add any the banks did not list
    for ev in sinfo.values():
        for p in ev['params']:
            if p['guid'] not in par_idx:
                par_idx[p['guid']] = params.add(s_off(p['name']), p['min'], p['max'], p['default'], p['flags'])
                pseek.append(0.0)

    # ---- curves, maps, automations, modulators
    tl_ctrl = set()
    for t in T['timeline'].values():
        for c in t.ctro:
            tl_ctrl.update(F.R(c).array())
    ctrl_src = {}
    for pl in T['pmlo'].values():
        for cg in pl.ctrls:
            ctrl_src[cg] = par_idx.get(pl.param, 0xFFFFFFFF)
    cpts = Table('fff')
    curves = Table('III')       # first point, count, x is a timeline position (1) or parameter value (0)
    curve_idx = {}

    def curve(cg, timeline):
        if (cg, timeline) in curve_idx:
            return curve_idx[(cg, timeline)]
        cv = T['curve'][cg]
        first = len(cpts.rows)
        for x, y, sh, _ in cv.points:
            if timeline:
                x = float(struct.unpack('<I', struct.pack('<f', x))[0])
            cpts.add(x, y, sh)
        i = curves.add(first, len(cv.points), 1 if timeline else 0)
        curve_idx[(cg, timeline)] = i
        return i
    mpts = Table('ff')
    maps = Table('II')
    map_idx = {}

    def mapping(mg):
        if mg not in T['map']:
            return 0xFFFFFFFF
        if mg not in map_idx:
            first = len(mpts.rows)
            for x, y in T['map'][mg].points:
                mpts.add(x, y)
            map_idx[mg] = maps.add(first, len(T['map'][mg].points))
        return map_idx[mg]
    autos = Table('III')        # curve, source parameter (0xFFFFFFFF = timeline), 0
    auto_idx = {}

    def auto(cg):
        if cg not in auto_idx:
            ct = T['ctrl'][cg]
            tl = cg in tl_ctrl
            auto_idx[cg] = autos.add(curve(ct.curve, tl), 0xFFFFFFFF if tl else ctrl_src.get(cg, 0xFFFFFFFF), 0)
        return auto_idx[cg]
    mods = Table('IIfI10f')     # kind (1 random, 0 envelope), property, amount, a (raw), values[10]
    mods_of = {}
    for mg, m in T['modu'].items():
        vals = list(struct.unpack('<%df' % (len(m._rest) // 4), m._rest[:len(m._rest) // 4 * 4]))[:10]
        vals += [0.0] * (10 - len(vals))
        mods_of.setdefault(m.target, []).append(
            (m.prop, mods.add(m.kind, m.prop, m.amount, struct.unpack('<I', struct.pack('<f', m.a))[0], *vals)))
    props = Table('IIIIII')     # property id, map, auto first, auto n, mod first, mod n

    def prop_list(plist, owner):
        rows = []
        mine = mods_of.get(owner, [])
        done = set()
        for pid, ptype, body in plist:
            r = F.R(body)
            mg = r.guid()
            cl = r.array()
            af, an = p_list([auto(c) for c in cl if c in T['ctrl']])
            mf, mn = p_list([mi for mp, mi in mine if mp == pid])
            done.add(pid)
            rows.append(props.add(pid, mapping(mg), af, an, mf, mn))
        for pid in sorted({mp for mp, _ in mine} - done):
            mf, mn = p_list([mi for mp, mi in mine if mp == pid])
            rows.append(props.add(pid, 0xFFFFFFFF, 0, 0, mf, mn))
        if not rows:
            return 0, 0
        return rows[0], len(rows)

    # ---- effects
    epar = []
    effects = Table('IIIII')    # type (| 0x10000 bypassed), param first (floats), param n, prop first, prop n
    fx_idx = {}
    for eg, ef in T['effect'].items():
        vals = F.dsp_params(ef.params)
        first = len(epar)
        for v in vals:
            epar.append(float(v) if isinstance(v, (int, float, bool)) else 0.0)
        pf, pn = prop_list(ef.props, eg)
        # bit 16: bypassed in the project (the flag byte after the type; FMOD plays such events dry)
        fx_idx[eg] = effects.add(ef.type | ((ef.flag & 1) << 16), first, len(vals), pf, pn)

    # Spatializers that take the event's own range (OVERRIDE_RANGE off; only cannongoblin): its
    # range is FMOD's default 1-20 units, and the game's units are pixels, so in play the sound is
    # always past it. FMOD then plays it at one level, centred and not fading further: 7.8 dB under
    # our centred 2D rendering of it (measured with the game's fmodstudio.dll at 30-1600 units).
    # Such events stay 2D here (the flags below) with that much off their own master bus.
    FAR_DB = -7.8
    far_bus = set()
    for g, e in T['event'].items():
        mb = T['bus'].get(e.mbus)
        if not mb or not (sinfo.get(g) or {}).get('is3d'):
            continue
        for eg in mb.effects:
            ef = T['effect'].get(eg)
            if ef and ef.type == 27 and len(F.dsp_params(ef.params)) > 23 and not F.dsp_params(ef.params)[23]:
                far_bus.add(e.mbus)
    if far_bus:
        print('%d event(s) with a spatializer on the event range: %+.1f dB, 2D' % (len(far_bus), FAR_DB))

    # ---- buses (two passes: indices first, then parents)
    buses = Table('IIfIIII')    # kind, parent, volume, fx first, fx n, prop first, prop n
    bus_idx = {g: i for i, g in enumerate(T['bus'])}
    kinds = {'GBUS': 0, 'MBUS': 1, 'IBUS': 2, 'RBUS': 3}
    for g, bu in T['bus'].items():
        ff, fn = p_list([fx_idx[e] for e in bu.effects if e in fx_idx])
        pf, pn = prop_list(bu.props, g)
        par = bus_idx.get(bu.parent, 0xFFFFFFFF) if bu.parent else 0xFFFFFFFF
        buses.add(kinds[bu.kind], par, bu.volume + (FAR_DB if g in far_bus else 0.0), ff, fn, pf, pn)

    # ---- instruments
    allinst = {}
    for k in ('wait', 'muit', 'slni', 'evit'):
        allinst.update(T[k])
    inst_idx = {g: i for i, g in enumerate(allinst)}
    insts = Table('IIffIIIIIIIIi')  # kind, wave/event, volume, pitch, start offset, bus, mode, list first,
    #                                list n, prop first, prop n, flags, loop count (-1 = forever)
    kind_no = {'wave': 0, 'multi': 1, 'silence': 2, 'event': 3}
    ev_guid_idx = {g: i for i, g in enumerate(T['event'])}
    for g, x in allinst.items():
        ref = 0xFFFFFFFF
        if x.kind == 'wave':
            ref = wave_idx.get(x.wav, 0xFFFFFFFF)
        elif x.kind == 'event':
            for gg in F.guids_in(x._body):
                if gg in ev_guid_idx:
                    ref = ev_guid_idx[gg]
                    break
        lf, ln = 0, 0
        mode = 0
        if x.kind == 'multi':
            mode = x.mode
            flat = []
            for eg, wgt in x.entries:
                flat += [inst_idx[eg], f2u(wgt)]
            lf, ln = p_list(flat)
            ln //= 2
        pf, pn = prop_list(x.props, g)
        bus = bus_idx.get(x.bus, 0xFFFFFFFF)
        insts.add(kind_no[x.kind], ref, x.volume, x.pitch, x.f114, bus, mode, lf, ln, pf, pn, x.f102, x.i24)

    # ---- timelines and transitions
    places = Table('III')       # instrument, start, length
    marks = Table('IIII')       # position, length, name, 0
    trans = Table('IIIIIfII')   # dest position, a, b, cond first, cond n, probability, flags, fade
    conds = Table('IIff')       # op (0 first, 1 and, 2 or), parameter, lo, hi
    # Fade curves of a transition timeline, per track: TRTL holds (bus GUID, curve GUID) pairs, the
    # source's fade-outs then the destination's fade-ins, x in timeline frames from the jump. A
    # track can cut at once (1 frame), fade over part of the transition, or only come in at its
    # end; one fade over the whole length for every track kept the old music on for seconds.
    tfads = Table('IIII')       # transition, bus, curve, direction (0 out, 1 in)
    tls = Table('IIIIII')       # place first/n, mark first/n, tran first/n
    tl_idx = {}
    # Instruments on an event's action sheet (FMOD 2.02: played when the event starts, not placed
    # on the timeline; only rampjump): the event names them directly and nothing places them.
    # They go on the event's timeline at 0, as long as their longest sound.
    placed = set()
    for t in T['timeline'].values():
        placed.update(ig for ig, _, _ in t.instruments)
    for m in T['muit'].values():
        placed.update(eg for eg, _ in m.entries)

    def inst_frames(ig, depth=0):
        x = allinst.get(ig)
        if not x or depth > 8:
            return 0
        if x.kind == 'wave':
            return wave_frames.get(x.wav, 0)
        if x.kind == 'multi':
            return max([inst_frames(eg, depth + 1) for eg, _ in x.entries] or [0])
        return 0
    action = {}
    for g, e in T['event'].items():
        for ig in F.guids_in(e._rest):
            if ig in allinst and ig not in placed and inst_frames(ig):
                action.setdefault(e.timeline, []).append((ig, 0, inst_frames(ig)))
    if action:
        print('%d event(s) with an action sheet' % len(action))
    for g, t in T['timeline'].items():
        pf = len(places.rows)
        for ig, st, ln in list(t.instruments) + action.get(g, []):
            places.add(inst_idx.get(ig, 0xFFFFFFFF), st, ln)
        mf = len(marks.rows)
        pos_of = {}
        for mg, pos, name, ln in t.markers:
            marks.add(pos, ln, s_off(name), 0)
            pos_of[mg] = pos
        tf = len(trans.rows)
        for trg in t.transitions:
            tr = T['tran'][trg]
            cf = len(conds.rows)
            for op, pg, lo, hi, _ in tr.conditions:
                conds.add({None: 0, 'and': 1, 'or': 2}[op], par_idx.get(pg, 0xFFFFFFFF), lo, hi)
            ti = trans.add(pos_of.get(tr.dest, 0), tr.a, tr.b, cf, len(conds.rows) - cf, tr.probability,
                           tr.flags, tr.fade)
            b = tr._trtl
            for i in range(0, len(b) - 31):
                bg, cg = b[i:i + 16], b[i + 16:i + 32]
                if bg in bus_idx and cg in T['curve'] and len(T['curve'][cg].points) >= 2:
                    pts = T['curve'][cg].points
                    tfads.add(ti, bus_idx[bg], curve(cg, True), 1 if pts[-1][1] > pts[0][1] else 0)
        tl_idx[g] = tls.add(pf, len(t.instruments) + len(action.get(g, [])), mf, len(t.markers), tf,
                            len(t.transitions))

    # Events that play a streamed waveform (FMOD's "stream" loading mode: the waveform record's last
    # u32 is 2; most music, a few long sfx). FMOD's scheduler runs ahead of the sound on these by
    # twice its streaming schedule delay (8192 samples by default), so a parameter change takes
    # their transitions about 0.34 s later than on other events (EV_STREAM in audio.c).
    def inst_streams(ig, depth=0):
        x = allinst.get(ig)
        if not x or depth > 8:
            return False
        if x.kind == 'wave':
            w = T['wav'].get(x.wav)
            return bool(w and len(w._raw) >= 14 and struct.unpack_from('<I', w._raw, 10)[0] == 2)
        if x.kind == 'multi':
            return any(inst_streams(eg, depth + 1) for eg, _ in x.entries)
        return False

    def event_streams(tlg):
        t = T['timeline'].get(tlg)
        return bool(t) and any(inst_streams(ig) for ig, _, _ in t.instruments)

    # Sustain points with a parameter condition (the timeline's third array: position, 32, 17,
    # parameter GUID, 0x5020, lo, hi): the cursor stops there while the parameter is in [lo, hi].
    # The intro's music waits at 0.1 s for state 1 (the game sets 0 at the room start); pizzaface's
    # shower and tvthrow too. Plain ones (8 bytes, pizzatime's) wait for a key-off: not kept.
    susts = Table('IIIff')   # timeline, position, parameter, lo, hi
    for g, t in T['timeline'].items():
        for el in t._a2:
            if len(el) >= 40 and struct.unpack_from('<I', el, 8)[0] == 17 and el[12:28] in par_idx:
                lo, hi = struct.unpack_from('<ff', el, 32)
                susts.add(tl_idx[g], struct.unpack_from('<I', el, 0)[0], par_idx[el[12:28]], lo, hi)
    print('%d sustain point(s) with a condition' % len(susts.rows))

    # ---- events
    events = Table('IIIIIIIIfffff' + 'IIII')
    # Pitch shifters that only detune (pitch 1 + random) play as a rate change in the runtime;
    # FMOD's FFT shifter changes the level in a sound-dependent way (+3.5 dB on tonal effects,
    # ~0 on speech), so the level difference measured against FMOD per event is stored (DGAN:
    # event index, dB). Made by a measuring script into out/detune_gain.json (see notes).
    dgan = []
    det_gain = {}
    dg_path = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'out', 'detune_gain.json')
    if os.path.exists(dg_path):
        det_gain = json.load(open(dg_path))
    else:
        print('note: %s not found, detuned events keep 0 dB' % dg_path)
    for g, e in T['event'].items():
        info = sinfo.get(g)
        if not info:
            print('warning: event %s not listed by FMOD Studio' % g.hex())
            info = dict(path='', length=0, oneshot=0, is3d=0, params=[])
        pf, pn = p_list([par_idx[p['guid']] for p in info['params'] if p['guid'] in par_idx])
        # spatializer settings from the master bus' pan effect
        spat = (1.0, 20.0, 0.0, 0.0, 0.0)
        mb = T['bus'].get(e.mbus)
        if mb:
            for eg in mb.effects:
                ef = T['effect'].get(eg)
                if ef and ef.type == 27:
                    v = F.dsp_params(ef.params)
                    spat = (v[12], v[13], v[15] if v[14] == 1 else 0.0, v[16] if v[14] == 1 else 0.0, float(v[11]))
        # 3D only with a spatializer on the event's master track (FMOD says 3D for 2 events without one)
        flags = (1 if info['oneshot'] else 0) | (2 if info['is3d'] and spat[1] > spat[0] + 1 and spat[1] != 20.0 else 0)
        if event_streams(e.timeline):
            flags |= 4
        gw = struct.unpack('<IIII', g)
        if info['path'] in det_gain:
            dgan.append(struct.pack('<If', len(events.rows), float(det_gain[info['path']])))
        events.add(s_off(info['path']), tl_idx[e.timeline], bus_idx.get(e.mbus, 0xFFFFFFFF),
                   bus_idx.get(e.ibus, 0xFFFFFFFF), flags, info['length'], pf, pn, *spat, *gw)

    # ---- write
    sections = [
        (b'STRS', bytes(strings)),
        (b'SETP', b''.join(struct.pack('<II', c, len(setups[c])) + setups[c] + b'\0' * (-len(setups[c]) % 4)
                           for c in crcs)),
        (b'WAVE', waves.bytes()), (b'SEEK', seeks.bytes()),
        (b'PARM', params.bytes()), (b'PSEK', struct.pack('<%df' % len(pseek), *pseek)), (b'CPTS', cpts.bytes()), (b'CURV', curves.bytes()),
        (b'MPTS', mpts.bytes()), (b'MAPS', maps.bytes()), (b'AUTO', autos.bytes()), (b'MODS', mods.bytes()),
        (b'PROP', props.bytes()), (b'EPAR', struct.pack('<%df' % len(epar), *epar)), (b'EFFX', effects.bytes()),
        (b'BUSS', buses.bytes()), (b'INST', insts.bytes()), (b'PLAC', places.bytes()), (b'MARK', marks.bytes()),
        (b'COND', conds.bytes()), (b'TRAN', trans.bytes()), (b'TIML', tls.bytes()), (b'EVNT', events.bytes()),
        (b'POOL', struct.pack('<%dI' % len(pool), *pool)),
        (b'DGAN', b''.join(dgan)),
        (b'TFAD', tfads.bytes()),
        (b'SUST', susts.bytes()),
    ]
    head = 12 + 12 * (len(sections) + 1)
    blob = bytearray()
    entries = []
    for sid, b in sections:
        while (head + len(blob)) % 16:
            blob.append(0)
        entries.append((sid, head + len(blob), len(b)))
        blob.extend(b)
    while (head + len(blob)) % 4096:
        blob.append(0)
    entries.append((b'DATA', head + len(blob), len(data)))
    with open(out + '.tmp', 'wb') as f:
        f.write(b'PTSD' + struct.pack('<II', VERSION, len(entries)))
        for sid, o, n in entries:
            f.write(sid + struct.pack('<II', o, n))
        f.write(blob)
        f.write(data)
    os.replace(out + '.tmp', out)
    print('wrote %s: %d events, %d sounds (%.1f MB of sound data, %d resident), %d instruments, %d buses, '
          '%d transitions, %d modulators' % (out, len(events.rows), len(waves.rows), len(data) / 1e6,
                              sum(r[7] for r in waves.rows), len(insts.rows), len(buses.rows), len(trans.rows),
                              len(mods.rows)))
    print('short sounds: %.1f MB at the start of DATA' % (resident_bytes / 1e6))
    print('tables %.1f KB' % (len(blob) / 1024))


if __name__ == '__main__':
    main()
