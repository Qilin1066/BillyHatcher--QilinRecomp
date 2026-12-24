#!/usr/bin/env python3
"""Resolve a BILLY_PROFILE sample file against the executable and print the hottest functions.

    profile_report.py <executable> <samples> [top] [top a thread]

The file (billyhatcher/src/profile.cpp) starts with "base <hex>", the
executable's load address; "thread <n> <tid> <name>" lines name the threads
sampled, "map <start> <end> <offset> <path>" lines the executable mappings
(for samples in libraries), and the rest are "<n>:<hexaddress> <count>".

On Linux addresses are mapped to symbols with `nm -C` (libraries: their
dynamic symbols). On Windows they are mapped with DbgHelp (SymFromAddr), from
the executable's PDB: build with -DQILIN_PROFILE_SYMBOLS=ON for one (system
DLLs: their exports). Without a PDB the lifted guest functions are still named,
from the executable's own table of them (guest address, host function) and its
.pdata function extents; the runtime's own functions are then "[the executable,
no symbol]" (a release build folds identical functions together, so a tiny
lifted function can stand for runtime code the same as it). A thread Windows has no name for is named by the function it
started in ("start@<address>" in the file).

Lifted guest functions are reported by name; a summary groups them as "lifted
guest code", and each thread gets its own total and top functions."""
import bisect, os, subprocess, sys

exe, samples = sys.argv[1], sys.argv[2]
top = int(sys.argv[3]) if len(sys.argv) > 3 else 40
per_thread_top = int(sys.argv[4]) if len(sys.argv) > 4 else 8
windows = sys.platform == 'win32'

base, threads, maps, raw = 0, {}, [], []
for line in open(samples, encoding='utf-8', errors='replace'):
    parts = line.split()
    if not parts:
        continue
    if parts[0] == 'base':
        base = int(parts[1], 16)
    elif parts[0] == 'thread':
        threads[int(parts[1])] = (parts[2], ' '.join(parts[3:]))
    elif parts[0] == 'map':
        maps.append((int(parts[1], 16), int(parts[2], 16), int(parts[3], 16), line.split(None, 4)[4].rstrip('\n')))
    else:
        t, a = parts[0].split(':') if ':' in parts[0] else ('0', parts[0])
        raw.append((int(t), int(a, 16), int(parts[1])))


def symbols(path, dynamic):
    out = []
    cmd = ['nm', '-C', '--defined-only'] + (['-D'] if dynamic else []) + [path]
    for line in subprocess.run(cmd, capture_output=True, text=True).stdout.splitlines():
        parts = line.split(' ', 2)
        if len(parts) == 3 and parts[1] in 'tTwWiI':
            out.append((int(parts[0], 16), parts[2]))
    out.sort()
    return out, [a for a, _ in out]


def nm_resolver():
    syms, starts = symbols(exe, False)
    lib_syms = {}

    # Which mappings are the executable's, and which files exist, asked once each: asked for every
    # address (two or three file system calls per mapping each time) they took most of a report's time.
    exists = {path: os.path.exists(path) for _, _, _, path in maps}
    exe_maps = [(lo, hi) for lo, hi, _, path in maps if exists[path] and os.path.samefile(path, exe)]
    cache = {}

    def name_of(a):
        if a not in cache:
            cache[a] = resolve(a)
        return cache[a]

    def resolve(a):
        r = a - base
        i = bisect.bisect_right(starts, r) - 1
        if i >= 0 and r >= 0 and r - starts[i] < 1 << 20 and (not maps or any(lo <= a < hi for lo, hi in exe_maps)):
            return syms[i][1]
        for lo, hi, off, path in maps:
            if lo <= a < hi and exists[path]:
                if path not in lib_syms:
                    lib_syms[path] = symbols(path, True)
                s, st = lib_syms[path]
                # The mapping's file offset is its address in the library for the usual layout.
                r = a - lo + off
                i = bisect.bisect_right(st, r) - 1
                return f'[{os.path.basename(path)}] {s[i][1]}' if i >= 0 else f'[{os.path.basename(path)}]'
        return '[outside every mapping: the kernel, generated code]'
    return name_of


def lifted_functions(path):
    """A Windows executable's lifted functions without its PDB: [(start, end, guest address, others)] by RVA.

    The lifted code's table of functions is a run of 16-byte entries {guest address, 0, host
    function's address}, the guest addresses rising; each host function's extent comes from
    .pdata, and so do the parts the compiler split off it: those whose unwind information is
    chained (UNW_FLAG_CHAININFO), followed back to the function they belong to. An extent that
    is not chained to a lifted function is another function (a runtime one placed after a lifted
    function that identical-code folding put among the runtime's), so it is left unnamed. A leaf
    function has no .pdata entry: it runs to the next function start that is known. Where
    identical-code folding left several lifted functions one host function, the lowest guest
    address names it and "others" counts the rest."""
    import struct
    with open(path, 'rb') as image:
        data = image.read()
    if data[:2] != b'MZ':
        return []
    pe = struct.unpack_from('<I', data, 0x3C)[0]
    sections, optional = struct.unpack_from('<H', data, pe + 6)[0], struct.unpack_from('<H', data, pe + 20)[0]
    image_base = struct.unpack_from('<Q', data, pe + 24 + 24)[0]
    table = {}
    for i in range(sections):
        h = pe + 24 + optional + 40 * i
        table[data[h:h + 8].rstrip(b'\0')] = struct.unpack_from('<IIII', data, h + 8)  # size, rva, raw size, raw offset
    if b'.pdata' not in table or b'.rdata' not in table:
        return []
    size, _, _, raw = table[b'.rdata']
    best, run, last = [], [], 0
    for at in range(raw, raw + size - 16, 8):
        guest, zero, host = struct.unpack_from('<IIQ', data, at)
        ok = 0x80000000 <= guest < 0x81800000 and zero == 0 and image_base < host < image_base + (1 << 31)
        if ok and run and guest > last and at == run[-1][0] + 16:
            run.append((at, guest, host - image_base))
        elif ok and not (run and at < run[-1][0] + 16):
            if len(run) > len(best):
                best = run
            run = [(at, guest, host - image_base)]
        elif not ok and run and at >= run[-1][0] + 16:
            if len(run) > len(best):
                best = run
            run = []
        if ok:
            last = guest
    if len(run) > len(best):
        best = run
    if len(best) < 16:
        return []
    starts = sorted((rva, guest) for _, guest, rva in best)
    sections = sorted((rva, rva + max(virtual, raw_size), raw_offset) for virtual, rva, raw_size, raw_offset in table.values())

    def file_offset(rva, length):
        for low, high, raw_offset in sections:
            if low <= rva and rva + length <= high and raw_offset + (rva - low) + length <= len(data):
                return raw_offset + (rva - low)
        return None

    def owner(begin, unwind):
        # The start of the function an extent belongs to: its own, or that of the entry its
        # chained unwind information names, followed to the end of the chain.
        for _ in range(32):
            at = file_offset(unwind, 4)
            if at is None or not data[at] >> 3 & 0x4:
                return begin
            chained = file_offset(unwind + 4 + 2 * ((data[at + 2] + 1) & ~1), 12)
            if chained is None:
                return None
            begin, _, unwind = struct.unpack_from('<III', data, chained)
        return None

    size, _, _, raw = table[b'.pdata']
    extents = sorted(struct.unpack_from('<III', data, o) for o in range(raw, raw + size - 11, 12) if struct.unpack_from('<I', data, o)[0])
    guests = {}
    for rva, guest in starts:
        guests.setdefault(rva, []).append(guest)
    out = []
    for begin, end, unwind in extents:
        start = owner(begin, unwind)
        if start in guests:
            out.append((begin, end, guests[start][0], len(guests[start]) - 1))
    known = sorted({begin for begin, _, _ in extents} | set(guests))
    named = {begin for begin, _, _, _ in out}
    for rva, folded in guests.items():
        i = bisect.bisect_right(known, rva)
        if rva not in named and i < len(known):
            out.append((rva, known[i], folded[0], len(folded) - 1))
    out.sort()
    return out


def dbghelp_resolver():
    # Each module the run had is loaded at its address in the run, so the samples' addresses
    # are looked up as they are.
    import ctypes
    from ctypes import wintypes as w

    class SymbolInfo(ctypes.Structure):
        _fields_ = [('SizeOfStruct', w.ULONG), ('TypeIndex', w.ULONG), ('Reserved', ctypes.c_uint64 * 2), ('Index', w.ULONG),
                    ('Size', w.ULONG), ('ModBase', ctypes.c_uint64), ('Flags', w.ULONG), ('Value', ctypes.c_uint64),
                    ('Address', ctypes.c_uint64), ('Register', w.ULONG), ('Scope', w.ULONG), ('Tag', w.ULONG),
                    ('NameLen', w.ULONG), ('MaxNameLen', w.ULONG), ('Name', ctypes.c_wchar * 1)]

    dbghelp = ctypes.WinDLL('dbghelp')
    dbghelp.SymInitializeW.argtypes = [w.HANDLE, w.LPCWSTR, w.BOOL]
    dbghelp.SymLoadModuleExW.argtypes = [w.HANDLE, w.HANDLE, w.LPCWSTR, w.LPCWSTR, ctypes.c_uint64, w.DWORD, ctypes.c_void_p, w.DWORD]
    dbghelp.SymLoadModuleExW.restype = ctypes.c_uint64
    dbghelp.SymFromAddrW.argtypes = [w.HANDLE, ctypes.c_uint64, ctypes.POINTER(ctypes.c_uint64), ctypes.c_void_p]
    dbghelp.SymSetOptions(0x2 | 0x200 | 0x80000)  # SYMOPT_UNDNAME, FAIL_CRITICAL_ERRORS, NO_PROMPTS
    process = w.HANDLE(0x51F0)  # any value: no process is read
    if not dbghelp.SymInitializeW(process, os.path.dirname(os.path.abspath(exe)), False):
        sys.exit('SymInitialize failed')
    modules = list(maps)
    if not any(os.path.normcase(os.path.abspath(m[3])) == os.path.normcase(os.path.abspath(exe)) for m in maps):
        modules.append((base, base + (1 << 30), 0, exe))  # (no map lines: the executable only)
    starts = sorted((lo, hi, path) for lo, hi, _, path in modules)
    for lo, hi, _, path in modules:
        dbghelp.SymLoadModuleExW(process, None, path, None, lo, hi - lo, None, 0)
    lifted, lifted_starts = [], []
    if not os.path.exists(os.path.splitext(exe)[0] + '.pdb'):
        lifted = lifted_functions(exe)
        lifted_starts = [b for b, _, _, _ in lifted]
        print(f'(no {os.path.splitext(os.path.basename(exe))[0]}.pdb beside the executable: {len(lifted)} lifted functions named from its own table,'
              ' the rest from exports only; build with -DQILIN_PROFILE_SYMBOLS=ON for all)', file=sys.stderr)
    buffer = ctypes.create_string_buffer(ctypes.sizeof(SymbolInfo) + 2 * 2048)
    info = ctypes.cast(buffer, ctypes.POINTER(SymbolInfo)).contents
    cache = {}

    def name_of(a):
        if a in cache:
            return cache[a]
        module = next((p for lo, hi, p in starts if lo <= a < hi), None)
        ctypes.memset(buffer, 0, ctypes.sizeof(SymbolInfo))
        info.SizeOfStruct = ctypes.sizeof(SymbolInfo)
        info.MaxNameLen = 2048
        displacement = ctypes.c_uint64(0)
        name = None
        if module and dbghelp.SymFromAddrW(process, a, ctypes.byref(displacement), buffer):
            name = ctypes.wstring_at(ctypes.addressof(info) + SymbolInfo.Name.offset, info.NameLen)
        if lifted and module and os.path.exists(module) and os.path.samefile(module, exe):
            i = bisect.bisect_right(lifted_starts, a - base) - 1
            if i >= 0 and a - base < lifted[i][1]:
                _, _, guest, others = lifted[i]
                name = f'qilin::gen::fn_{guest:08X}' + (f' (and {others} identical, folded together)' if others else '')
        if module is None:
            name = '[outside every module: generated code]'
        elif not (os.path.exists(module) and os.path.samefile(module, exe)):
            name = f'[{os.path.basename(module)}] {name or "?"}'
        elif name is None:
            name = '[the executable, no symbol]'
        cache[a] = name
        return name
    return name_of


name_of = dbghelp_resolver() if windows else nm_resolver()


def thread_name(t):
    if t not in threads:
        return '?'
    tid, name = threads[t]
    if name.startswith('start@'):
        name = f'started in {name_of(int(name[6:], 16))}'
    return f'{name} (tid {tid})'


counts, per_thread, total = {}, {}, 0
for t, a, n in raw:
    name = name_of(a)
    total += n
    counts[name] = counts.get(name, 0) + n
    d = per_thread.setdefault(t, {})
    d[name] = d.get(name, 0) + n
print(f'{total} samples')
for name, n in sorted(counts.items(), key=lambda x: -x[1])[:top]:
    print(f'{100 * n / total:6.2f}%  {name[:150]}')
groups = {}
for name, n in counts.items():
    g = 'lifted guest code' if name.startswith('qilin::gen::fn_') else name
    groups[g] = groups.get(g, 0) + n
print('--- grouped')
for name, n in sorted(groups.items(), key=lambda x: -x[1])[:10]:
    print(f'{100 * n / total:6.2f}%  {name[:150]}')
print('--- by thread')
for t, d in sorted(per_thread.items(), key=lambda x: -sum(x[1].values())):
    n = sum(d.values())
    if n * 200 < total:
        continue
    lifted = sum(v for k, v in d.items() if k.startswith('qilin::gen::fn_'))
    print(f'{100 * n / total:6.2f}%  thread {t}: {thread_name(t)}; lifted guest code {100 * lifted / n:.0f}% of it')
    for name, v in sorted(d.items(), key=lambda x: -x[1])[:per_thread_top]:
        print(f'          {100 * v / n:6.2f}%  {name[:130]}')
