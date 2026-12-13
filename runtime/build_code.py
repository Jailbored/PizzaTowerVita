"""Compiles the C that `ptconvert <game> --code <dir>` wrote into a code file.

usage: python build_code.py <dir> pc|vita [output]
  pc   -> <dir>/pt_code.dll  (PT_CODE=<path> for the PC builds)
  vita -> <dir>/pt.code      (copy to ux0:data/PizzaTower/)
Uses Zig (ZIG env var, default: the Builder project's copy), one compiler per CPU core.

The Vita gives a process only limited executable (VM) memory, and refused one 30 MB block,
so pt.code is a pack of parts that each fit a PART_MB block (env PT_PART_MB, default 2).
Each part is linked from all the objects plus its own table; --gc-sections keeps only the
functions that table lists. With <dir>/hot.txt ("entry calls" lines, from a PC run with
PT_CODE_COUNT=<file>) the most-called code goes into the first parts, so if the console
runs out of VM memory the code left to the interpreter is the least used.

The console loads ~16 MB of parts, and -O2 code is 29 MB. So only the PT_HOT_FUNCS (default
500) most-called functions are built for speed; the rest go into parts built small (-Oz,
AOT_SMALL: aot_api.h's larger helpers out of line), 17 MB for all of them, so about three
times as many functions are native. A part is built one way or the other, never mixed.
"""
import concurrent.futures
import glob
import os
import re
import struct
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ZIG = os.environ.get('ZIG', r'C:\Code\Builder\tools\zig-windows-x86_64-0.13.0\zig.exe')

COMMON = ['-O2', '-I', os.path.join(HERE, 'src'), '-fno-strict-aliasing',
          '-Wno-unused-label', '-Wno-unused-variable', '-Wno-unused-but-set-variable']
TARGETS = {
    'pc': ['-target', 'x86_64-windows-gnu'],
    'vita': ['-target', 'thumb-linux-musleabihf', '-mcpu=cortex_a9', '-mfpu=neon', '-fPIC',
             '-ffreestanding', '-fvisibility=hidden', '-fno-stack-protector',
             '-ffunction-sections', '-fdata-sections',
             '-fno-unwind-tables', '-fno-asynchronous-unwind-tables', '-DAOT_VITA=1'],
}
LINK = {
    'pc': ['-target', 'x86_64-windows-gnu', '-shared'],
    'vita': ['-target', 'thumb-linux-musleabihf', '-mcpu=cortex_a9', '-shared', '-nostdlib',
             '-Wl,-z,notext', '-Wl,-Bsymbolic', '-Wl,--gc-sections', '-Wl,--hash-style=sysv', '-s'],
}
PACK_MAGIC = 0x50434f41   # "AOCP", as in aot_api.h
MB = 1 << 20


def compile_all(srcs, objdir, flags):
    os.makedirs(objdir, exist_ok=True)

    def one(src):
        obj = os.path.join(objdir, os.path.basename(src)[:-2] + '.o')
        if os.path.exists(obj) and os.path.getmtime(obj) >= os.path.getmtime(src):
            return obj, ''
        r = subprocess.run([ZIG, 'cc', *flags, *COMMON, '-c', '-o', obj, src], capture_output=True, text=True)
        return (obj, '') if r.returncode == 0 else (None, r.stderr)

    objs = []
    with concurrent.futures.ThreadPoolExecutor(max_workers=os.cpu_count() or 4) as ex:
        for i, (obj, err) in enumerate(ex.map(one, srcs)):
            if obj is None:
                print(err[:4000])
                return None
            objs.append(obj)
            print(f'\r  compiled {i + 1}/{len(srcs)}', end='', flush=True)
    print()
    return objs


def func_sizes(obj):
    """sizes of the .text.cN sections of an ARM ELF object: {N: bytes}"""
    data = open(obj, 'rb').read()
    shoff, = struct.unpack_from('<I', data, 0x20)
    shentsize, shnum, shstrndx = struct.unpack_from('<HHH', data, 0x2e)
    secs = [struct.unpack_from('<10I', data, shoff + i * shentsize) for i in range(shnum)]
    stro = secs[shstrndx][4]
    out = {}
    for s in secs:
        end = data.index(b'\0', stro + s[0])
        name = data[stro + s[0]:end].decode('latin-1')
        m = re.fullmatch(r'\.text\.c(\d+)', name)
        if m:
            out[int(m.group(1))] = s[5]
    return out


def image_size(path):
    """bytes of memory an ELF shared object needs (end of its highest PT_LOAD)"""
    data = open(path, 'rb').read()
    phoff, = struct.unpack_from('<I', data, 0x1c)
    phentsize, phnum = struct.unpack_from('<HH', data, 0x2a)
    top = 0
    for i in range(phnum):
        ptype, _, vaddr, _, _, memsz, _, _ = struct.unpack_from('<8I', data, phoff + i * phentsize)
        if ptype == 1:
            top = max(top, vaddr + memsz)
    return top


def part_source(funcs):
    lines = ['/* made by build_code.py from ptconvert output; not for distribution */',
             '#define AOT_GENERATED 1', '#include "aot_api.h"', '#include "aot_info.h"', '']
    lines += [f'RValue c{n}(VM *vm, const AotApi *A);' for n in funcs]
    lines.append('static const int32_t idx[] = { ' + ', '.join(str(n) for n in funcs) + ' };')
    lines.append('static const AotFn fns[] = { ' + ', '.join(f'c{n}' for n in funcs) + ' };')
    lines.append(f'AOT_EXPORT const AotInfo pt_code_info = {{ AOT_INFO_HEAD, {len(funcs)}, idx, fns }};')
    lines.append('AOT_EXPORT const unsigned __stack_chk_guard = 0x5054c0deu;')
    return '\n'.join(lines) + '\n'


SMALL = ['-DAOT_SMALL=1']


def small_flags(flags):
    return [('-Oz' if f == '-O2' else f) for f in flags] + SMALL


def build_vita(d, out):
    srcs = sorted(f for f in glob.glob(os.path.join(d, 'aot_*.c')) if not f.endswith('aot_table.c'))
    t0 = time.time()
    objs = compile_all(srcs, os.path.join(d, 'obj_vita'), TARGETS['vita'] + ['-I', d])
    if objs is None:
        return 1
    small_objs = compile_all(srcs, os.path.join(d, 'obj_vita_small'), small_flags(TARGETS['vita'] + COMMON) + ['-I', d])
    if small_objs is None:
        return 1
    print(f'  compiled in {time.time() - t0:.0f} s')
    sizes, small_sizes = {}, {}
    for o in objs:
        sizes.update(func_sizes(o))
    for o in small_objs:
        small_sizes.update(func_sizes(o))
    hot = {}
    hot_path = os.path.join(d, 'hot.txt')
    if os.path.exists(hot_path):
        for line in open(hot_path):
            p = line.split()
            if len(p) >= 2:
                hot[int(p[0])] = int(p[1])
    order = sorted(sizes, key=lambda n: (-hot.get(n, 0), n))
    n_hot = int(os.environ.get('PT_HOT_FUNCS', '500'))
    part_mb = int(os.environ.get('PT_PART_MB', '2'))
    partdir = os.path.join(d, 'parts')
    os.makedirs(partdir, exist_ok=True)
    flags = TARGETS['vita'] + ['-I', d]
    parts = []
    pos = 0
    while pos < len(order):
        budget = part_mb * MB - 128 * 1024
        small = pos >= n_hot
        end = len(order) if small else min(n_hot, len(order))
        fsz = small_sizes if small else sizes
        while True:
            funcs, used = [], 0
            while pos + len(funcs) < end:
                n = order[pos + len(funcs)]
                if funcs and used + fsz.get(n, sizes[n]) + 8 > budget:
                    break
                funcs.append(n)
                used += fsz.get(n, sizes[n]) + 8
            k = len(parts)
            src = os.path.join(partdir, f'part_{k:03d}.c')
            with open(src, 'w') as f:
                f.write(part_source(funcs))
            pobj = os.path.join(partdir, f'part_{k:03d}.o')
            so = os.path.join(partdir, f'part_{k:03d}.so')
            cflags = small_flags(flags + COMMON) if small else flags + COMMON
            r = subprocess.run([ZIG, 'cc', *cflags, '-c', '-o', pobj, src], capture_output=True, text=True)
            if r.returncode == 0:
                r = subprocess.run([ZIG, 'cc', *LINK['vita'], '-o', so, pobj, *(small_objs if small else objs)],
                                   capture_output=True, text=True)
            if r.returncode != 0:
                print(r.stderr[:4000])
                return 1
            size = image_size(so)
            if size <= part_mb * MB or len(funcs) == 1:
                break
            budget -= size - part_mb * MB + 16 * 1024   # over: try again with fewer functions
        pos += len(funcs)
        hot_calls = sum(hot.get(n, 0) for n in funcs)
        parts.append(open(so, 'rb').read())
        print(f'  part {k}: {len(funcs)} functions{" (small)" if small else ""}, {size / MB:.2f} MB, '
              f'{hot_calls} calls in the profile', flush=True)
    # the pack: magic, count, (offset, size) per part, then the parts 16-byte aligned
    off = 8 + 8 * len(parts)
    table = []
    for p in parts:
        off = (off + 15) & ~15
        table.append((off, len(p)))
        off += len(p)
    with open(out, 'wb') as f:
        f.write(struct.pack('<II', PACK_MAGIC, len(parts)))
        for o, s in table:
            f.write(struct.pack('<II', o, s))
        for (o, s), p in zip(table, parts):
            f.write(b'\0' * (o - f.tell()))
            f.write(p)
    print(f'  {len(parts)} parts, {os.path.getsize(out) / MB:.1f} MB in {time.time() - t0:.0f} s -> {out}')
    return 0


def build_pc(d, out):
    srcs = sorted(glob.glob(os.path.join(d, 'aot_*.c')))
    t0 = time.time()
    objs = compile_all(srcs, os.path.join(d, 'obj_pc'), TARGETS['pc'] + ['-I', d])
    if objs is None:
        return 1
    print(f'  compiled in {time.time() - t0:.0f} s; linking {out}')
    r = subprocess.run([ZIG, 'cc', *LINK['pc'], '-o', out, *objs], capture_output=True, text=True)
    if r.returncode != 0:
        print(r.stderr[:4000])
        return 1
    print(f'  {os.path.getsize(out) / MB:.1f} MB in {time.time() - t0:.0f} s')
    return 0


def main():
    if len(sys.argv) < 3 or sys.argv[2] not in TARGETS:
        print(__doc__)
        return 1
    d, target = sys.argv[1], sys.argv[2]
    out = sys.argv[3] if len(sys.argv) > 3 else os.path.join(d, 'pt_code.dll' if target == 'pc' else 'pt.code')
    return build_pc(d, out) if target == 'pc' else build_vita(d, out)


if __name__ == '__main__':
    sys.exit(main())
