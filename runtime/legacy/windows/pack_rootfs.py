"""Write an uncompressed Windows runtime rootfs pack."""

import argparse
from collections import deque
from itertools import chain
from pathlib import Path, PurePosixPath
import shutil
import struct


def resolve_guest_path(root, relative):
    path = root
    remaining = deque(relative.parts)
    links = 0
    while remaining:
        name = remaining.popleft()
        if name == '..':
            if path != root:
                path = path.parent
            continue
        component = path / name
        if not component.is_symlink():
            path = component
            continue
        links += 1
        if links > 40:
            return None
        target = PurePosixPath(component.readlink().as_posix())
        if target.is_absolute():
            path = root
        remaining.extendleft(reversed(target.parts[bool(target.anchor):]))
    return path


def pack_rootfs(root, archive_path, folders):
    files = {}
    for path in chain.from_iterable((root / folder).rglob('*') for folder in folders):
        if path == archive_path:
            continue
        name = ('/' + path.relative_to(root).as_posix()).encode()
        if path.is_symlink():
            files[name] = path.readlink().as_posix().encode() + b'\0'
        elif path.is_file():
            files[name] = path
        elif path.is_dir():
            files[name + b'/'] = None
    files = sorted(files.items())
    strings = b''.join(name + b'\0' for name, _ in files)
    path_offset = 24 + 24 * len(files)
    pool_end = path_offset + len(strings)
    data_offset = pool_end
    locations = {}
    link_flag = 1 << 63
    with archive_path.open('wb') as archive:
        archive.write(struct.pack('<8sQQ', b'ELFROOT2', len(files), pool_end))
        for name, entry in files:
            if entry is not None and entry not in locations:
                size = len(entry) if isinstance(entry, bytes) else entry.stat().st_size
                locations[entry] = data_offset, size
                data_offset += size
            offset, size = locations[entry] if entry is not None else (pool_end, 0)
            if isinstance(entry, bytes):
                size |= link_flag
            archive.write(struct.pack('<QQQ', path_offset, offset, size))
            path_offset += len(name) + 1
        archive.write(strings)
        for entry in locations:
            if isinstance(entry, bytes):
                archive.write(entry)
            else:
                with entry.open('rb') as source:
                    shutil.copyfileobj(source, archive)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('rootfs', type=Path)
    parser.add_argument('output', type=Path)
    args = parser.parse_args()
    root = args.rootfs.resolve()
    for name in ('bin/sh', 'lib/ld-musl-x86_64.so.1'):
        program = resolve_guest_path(root, Path(name))
        if not program or not program.is_file():
            parser.error(f'{root} is missing /{name}')
        with program.open('rb') as source:
            header = source.read(20)
        if not header.startswith(b'\x7fELF\x02\x01') or header[18:20] != b'\x3e\x00':
            parser.error(f'/{name} must be a little-endian x86-64 ELF')
    pack_rootfs(root, args.output.resolve(), ('.',))
