#!/usr/bin/env python3
"""Choose the upstream musl objects the native wasm32 guest SDK keeps (refactor/54-native-wasm-guest.md).

usage: wasm_objects.py pure VMIA_LIBC_O OBJECT...

Prints, one per line, the objects that may go into libvmia_musl_pure.a: those that neither reach
WASI (a symbol named __wasi_* or __imported_wasi_*, defined or not) nor define a global symbol
that VMIA_LIBC_O defines too. The last line on stderr says how many were kept and filtered.

It reads the objects' symbol tables itself (the "linking" custom section of a relocatable
WebAssembly object, https://github.com/WebAssembly/tool-conventions/blob/main/Linking.md) rather
than asking the host's nm: zig ships no llvm-nm, and GNU nm, the nm of most Linux hosts, lists
nothing in a WebAssembly object, so the filter would keep everything.
"""

import sys

SYMTAB = 8                      # WASM_SYMBOL_TABLE, a subsection of "linking"
KIND_FUNCTION, KIND_DATA, KIND_GLOBAL, KIND_SECTION, KIND_TAG, KIND_TABLE = range(6)
FLAG_LOCAL = 0x02
FLAG_UNDEFINED = 0x10
FLAG_EXPLICIT_NAME = 0x40
IMPORT_SECTION = 2
# An import's description after its field name, by kind: function 0, table 1, memory 2, global 3, tag 4.
IMPORT_KINDS = {0: KIND_FUNCTION, 3: KIND_GLOBAL, 4: KIND_TAG, 1: KIND_TABLE}


class Reader:
    def __init__(self, data, pos=0, end=None):
        self.data, self.pos, self.end = data, pos, len(data) if end is None else end

    def byte(self):
        if self.pos >= self.end:
            raise ValueError('truncated')
        b = self.data[self.pos]
        self.pos += 1
        return b

    def uleb(self):
        value = shift = 0
        while True:
            b = self.byte()
            value |= (b & 0x7f) << shift
            if not b & 0x80:
                return value
            shift += 7
            if shift > 63:
                raise ValueError('LEB128 too long')

    def bytes(self, n):
        if self.pos + n > self.end:
            raise ValueError('truncated')
        out = self.data[self.pos:self.pos + n]
        self.pos += n
        return out

    def name(self):
        return self.bytes(self.uleb()).decode('utf-8')


def skip_limits(r):
    flags = r.byte()
    r.uleb()
    if flags & 1:
        r.uleb()


def read_imports(r):
    """The field names of the imports of each kind, in index order."""
    names = {KIND_FUNCTION: [], KIND_GLOBAL: [], KIND_TAG: [], KIND_TABLE: []}
    for _ in range(r.uleb()):
        r.name()
        field = r.name()
        kind = r.byte()
        if kind == 0:
            r.uleb()
        elif kind == 1:
            r.byte()
            skip_limits(r)
        elif kind == 2:
            skip_limits(r)
        elif kind == 3:
            r.byte()
            r.byte()
        elif kind == 4:
            r.byte()
            r.uleb()
        else:
            raise ValueError(f'import kind {kind}')
        if kind in IMPORT_KINDS:
            names[IMPORT_KINDS[kind]].append(field)
    return names


def symbols(path):
    """(defined global names, every name) of a relocatable WebAssembly object."""
    with open(path, 'rb') as f:
        data = f.read()
    if data[:4] != b'\0asm':
        raise ValueError(f'{path}: not a WebAssembly object')
    r = Reader(data, 8)
    imports = {KIND_FUNCTION: [], KIND_GLOBAL: [], KIND_TAG: [], KIND_TABLE: []}
    linking = None
    while r.pos < r.end:
        sid = r.byte()
        size = r.uleb()
        body = Reader(data, r.pos, r.pos + size)
        r.pos += size
        if sid == IMPORT_SECTION:
            imports = read_imports(body)
        elif sid == 0 and body.name() == 'linking':
            linking = body
    defined, every = set(), set()
    if linking is None:
        return defined, every
    linking.uleb()                                  # version
    while linking.pos < linking.end:
        kind = linking.byte()
        size = linking.uleb()
        sub = Reader(data, linking.pos, linking.pos + size)
        linking.pos += size
        if kind != SYMTAB:
            continue
        for _ in range(sub.uleb()):
            skind = sub.byte()
            flags = sub.uleb()
            name = None
            if skind in (KIND_FUNCTION, KIND_GLOBAL, KIND_TAG, KIND_TABLE):
                index = sub.uleb()
                if not flags & FLAG_UNDEFINED or flags & FLAG_EXPLICIT_NAME:
                    name = sub.name()
                elif index < len(imports[skind]):
                    name = imports[skind][index]
            elif skind == KIND_DATA:
                name = sub.name()
                if not flags & FLAG_UNDEFINED:
                    sub.uleb()
                    sub.uleb()
                    sub.uleb()
            elif skind == KIND_SECTION:
                sub.uleb()
            else:
                raise ValueError(f'{path}: symbol kind {skind}')
            if name is None:
                continue
            every.add(name)
            if not flags & (FLAG_UNDEFINED | FLAG_LOCAL):
                defined.add(name)
    return defined, every


def reaches_wasi(names):
    return any('__wasi_' in n or '__imported_wasi_' in n for n in names)


def pure(vmia_libc, objects):
    own, _ = symbols(vmia_libc)
    if not own:
        raise ValueError(f'{vmia_libc}: no defined symbols read; the filter would keep everything')
    kept = skipped = 0
    for obj in objects:
        defined, every = symbols(obj)
        if reaches_wasi(every) or defined & own:
            skipped += 1
            continue
        print(obj)
        kept += 1
    print(f'kept {kept} pure-C musl objects (filtered {skipped} WASI/overlapping objects)', file=sys.stderr)


def main(argv):
    if len(argv) < 3 or argv[1] != 'pure':
        print(__doc__.split('\n\n')[1], file=sys.stderr)
        return 2
    try:
        pure(argv[2], argv[3:])
    except (OSError, ValueError, UnicodeDecodeError) as e:
        print(f'wasm_objects: {e}', file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
