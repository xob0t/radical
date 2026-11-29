"""Code and data size of the Vita gate 1 eboot by origin, from the GNU ld map file.

    python -I tools/vita-il2cpp/size_report.py <radical_il2cpp_test.map> [--top 15]

Groups every input section kept in the final link by the archive (or object) it came from: the IL2CPP output
(libil2cpp_generated.a), Unity's libil2cpp (libil2cpp_vm.a: libil2cpp, its brotli, zlib and xxHash), Boehm
(libvita_gc.a), our OS layer and host, libstdc++, newlib and the other toolchain libraries. Prints bytes per output
section kind (.text, .rodata, .data, .bss, unwind tables). Nothing is written.
"""
import argparse
import collections
import re
import sys

KINDS = [('.text', 'text'), ('.rodata', 'rodata'), ('.ARM.extab', 'unwind'), ('.ARM.exidx', 'unwind'),
         ('.data', 'data'), ('.bss', 'bss'), ('COMMON', 'bss'), ('.init_array', 'data'), ('.fini_array', 'data')]
COLUMNS = ['text', 'rodata', 'unwind', 'data', 'bss']
# An input section line: " .text.name   0xADDR   0xSIZE  origin", or the name alone with the rest on the next line.
LINE = re.compile(r'^ (\S+)\s+0x([0-9a-f]+)\s+0x([0-9a-f]+)\s+(\S.*)$')
NAME_ONLY = re.compile(r'^ (\S+)$')
CONT = re.compile(r'^\s+0x([0-9a-f]+)\s+0x([0-9a-f]+)\s+(\S.*)$')


def origin_group(origin):
    m = re.search(r'([^/\\]+\.a)\(', origin)
    lib = m.group(1) if m else origin.split('/')[-1]
    names = {
        'libil2cpp_generated.a': 'IL2CPP output (managed code)',
        'libil2cpp_vm.a': "Unity's libil2cpp (+brotli, zlib, xxHash)",
        'libvita_gc.a': 'Boehm GC (bdwgc) + our platform layer',
        'libil2cpp_vita_os.a': 'our OS layer and Baselib',
        'libstdc++.a': 'libstdc++', 'libsupc++.a': 'libstdc++',
        'libc.a': 'newlib', 'libm.a': 'newlib', 'libpthread.a': 'pthread-embedded',
        'libgcc.a': 'libgcc', 'libgcc_eh.a': 'libgcc',
    }
    if lib in names:
        return names[lib]
    if 'host/' in origin or 'radical_il2cpp_test.dir' in origin:
        return 'our host and test natives'
    if lib.startswith('libSce') or lib.startswith('lib') and lib.endswith('_stub.a'):
        return 'kernel/system stubs'
    return 'other: ' + lib


def kind_of(section):
    for prefix, kind in KINDS:
        if section == prefix or section.startswith(prefix + '.') or (prefix == 'COMMON' and section == 'COMMON'):
            return kind
    return None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('map')
    ap.add_argument('--top', type=int, default=0, help='also list the largest objects of the generated code and libil2cpp')
    args = ap.parse_args()
    lines = open(args.map, encoding='utf-8', errors='replace').read().split('\n')
    try:
        start = next(i for i, l in enumerate(lines) if l.startswith('Linker script and memory map'))
    except StopIteration:
        sys.exit('not a GNU ld map')
    totals = collections.defaultdict(lambda: collections.Counter())
    objects = collections.Counter()
    pending = None
    for line in lines[start:]:
        if line.startswith('/DISCARD/'):
            break
        m = LINE.match(line)
        if not m and pending:
            c = CONT.match(line)
            if c:
                m = (pending, c.group(1), c.group(2), c.group(3))
            pending = None
        elif m:
            m = (m.group(1), m.group(2), m.group(3), m.group(4))
        if not m:
            n = NAME_ONLY.match(line)
            pending = n.group(1) if n else None
            continue
        section, addr, size, origin = m
        size = int(size, 16)
        kind = kind_of(section)
        if not kind or size == 0 or int(addr, 16) == 0:
            continue
        group = origin_group(origin)
        totals[group][kind] += size
        if args.top and kind == 'text':
            objects[origin.strip()] += size
    width = max(len(g) for g in totals) + 2
    print(f"{'origin':<{width}}" + ''.join(f'{c:>12}' for c in COLUMNS) + f"{'total':>12}")
    grand = collections.Counter()
    for group, counts in sorted(totals.items(), key=lambda kv: -sum(kv[1].values())):
        grand.update(counts)
        print(f'{group:<{width}}' + ''.join(f'{counts[c] / 1024:>11.1f}K' for c in COLUMNS) +
              f'{sum(counts.values()) / 1024:>11.1f}K')
    print(f"{'all':<{width}}" + ''.join(f'{grand[c] / 1024:>11.1f}K' for c in COLUMNS) + f'{sum(grand.values()) / 1024:>11.1f}K')
    if args.top:
        print(f'\nlargest objects by .text:')
        for origin, size in objects.most_common(args.top):
            print(f'{size / 1024:>10.1f}K  {origin}')


if __name__ == '__main__':
    main()
