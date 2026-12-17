#!/usr/bin/env python3
"""Packs a directory or a tar archive into an ELFROOT3 rootfs image (runtime/core/fs/imagefs.h).

Usage: python3 runtime/tools/pack_rootfs.py DIRECTORY_OR_TARBALL OUTPUT.pack

pack_rootfs and pack_rootfs_tar are imported by tests/windows/fixtures.py, tools/wine_smoke.sh and
tests/migrate/run.sh.
"""

import os
from pathlib import Path
import shutil
import stat
import struct
import sys


OWNER_XATTR = 'user.vmia.owner'  # runtime/core/fd/owner.h

# Where a program or library's bytes start in the image, so that a loader maps them instead of copying
# (runtime/core/task/image.c, "The direct way"): on a multiple of the coarsest granule a host maps
# files in (Windows', 64 KiB; every page size divides it), and with room after them for the one view
# a Windows loader maps of the whole file (MAPPED_ROOM). Only ELF files of MAPPED_MIN_BYTES and more:
# a smaller one is copied as fast as it is mapped, and its alignment would cost more room than it
# saves. Readers of the image see no difference: a record's offset says where its bytes are.
MAPPED_ALIGN = 1 << 16
MAPPED_MIN_BYTES = 512 << 10


def mapped_view(head, length):
    """How many bytes a Windows loader's view of an ELF file of `length` bytes covers (0: none), from
    its first bytes `head` (its program headers among them), as the loader's map_view (core/task/image.c)
    works it out: to the granule after the last loadable segment that lies in the file where it lies
    in memory, and no further than the image."""
    if len(head) < 64 or head[:4] != b'\x7fELF' or head[4] != 2 or head[5] != 1:
        return 0
    phoff, = struct.unpack_from('<Q', head, 32)
    phentsize, phnum = struct.unpack_from('<HH', head, 54)
    if phentsize < 56 or phoff + phentsize * phnum > len(head):
        return 0
    page = 4096
    loads = []
    for i in range(phnum):
        kind, _, offset, address, _, file_size, memory_size, _ = struct.unpack_from('<IIQQQQQQ', head, phoff + i * phentsize)
        if kind == 1:
            loads.append((offset, address, file_size, memory_size))
    if not loads:
        return 0
    low = loads[0][1] & ~(page - 1)
    span = max(address + memory_size for _, address, _, memory_size in loads) - low
    span = (span + page - 1) & ~(page - 1)
    view = 0
    for offset, address, file_size, _ in loads:
        lead = address & (page - 1)
        if file_size and (offset & (page - 1)) == lead:
            offset, address, file_size = offset - lead, address - lead, file_size + lead
        if file_size and address - low == offset:
            view = (offset + file_size + MAPPED_ALIGN - 1) // MAPPED_ALIGN * MAPPED_ALIGN
    return min(view, span)


def mapped_room(head, length):
    """(alignment, bytes the image must hold from the file's start) for a file of `length` bytes whose
    first bytes are `head`: (1, length) for one a loader does not map."""
    if length < MAPPED_MIN_BYTES:
        return 1, length
    view = mapped_view(head, length)
    return (MAPPED_ALIGN, max(length, view)) if view else (1, length)


def owner_record(path):
    if hasattr(os, 'getxattr'):
        return os.getxattr(path, OWNER_XATTR, follow_symlinks=False)
    if sys.platform == 'darwin':
        # macOS Python builds may omit os.getxattr. Darwin's final two
        # arguments are the position and options (XATTR_NOFOLLOW = 1).
        import ctypes
        buf = ctypes.create_string_buffer(24)
        getxattr = ctypes.CDLL(None).getxattr
        getxattr.restype = ctypes.c_ssize_t
        getxattr.argtypes = (ctypes.c_char_p, ctypes.c_char_p, ctypes.c_void_p,
                             ctypes.c_size_t, ctypes.c_uint32, ctypes.c_int)
        size = getxattr(os.fsencode(path), OWNER_XATTR.encode(), buf, len(buf), 0, 1)
        if size > 0:
            return buf.raw[:size]
    return b''


def host_owner(path, status):
    """The guest owner of a host file: what the guest recorded (runtime/core/fd/owner.h), else root.

    Returns (mode, uid, gid), the mode with the record's permission bits.
    """
    try:
        record = owner_record(path)
    except (AttributeError, OSError):
        return status.st_mode, 0, 0
    if (len(record), record[:1]) not in ((16, b"\x01"), (24, b"\x02")):
        return status.st_mode, 0, 0
    uid, gid, bits = struct.unpack_from('<III', record, 4)
    mode = (status.st_mode & ~0o7777) | (bits & 0o7777) if record[1] & 1 else status.st_mode | (bits & 0o7000)
    return mode, uid, gid


def write_image(archive_path, entries, hot=None):
    """Writes an ELFROOT3 image (runtime/core/fs/imagefs.h) of `entries`.

    `entries` maps a guest path (bytes) to (mode, uid, gid, length, data key, data[, mtime]):
    `data` is bytes, or a Copier; entries with the same data key share one copy. `mtime` is
    optional Unix seconds (uint32, default 0). Large ELF files start on MAPPED_ALIGN with room
    after them (mapped_room). If `hot` is given (guest paths), their bytes are placed contiguously
    at the front of the data region while keeping the path index sorted.
    """
    names = sorted(entries)
    hot_set = {os.fsencode(p) for p in hot} if hot else set()
    data_order = sorted(names, key=lambda n: (0 if n in hot_set else 1, n)) if hot_set else names
    path_offset = 24 + 40 * len(names)
    pool_end = path_offset + sum(len(name) + 1 for name in names)
    data_offset = pool_end
    records, data, shared = [], [], {}
    for name in data_order:
        entry = entries[name]
        mode, uid, gid, length, key, contents = entry[:6]
        if key not in shared:
            head = contents.head() if isinstance(contents, Copier) else bytes(contents[:65536])
            alignment, room = mapped_room(head, length) if stat.S_ISREG(mode) else (1, length)
            data_offset = (data_offset + alignment - 1) // alignment * alignment
            shared[key] = data_offset
            data.append((data_offset, contents))
            data_offset += room
    for name in names:
        entry = entries[name]
        mode, uid, gid, length, key = entry[:5]
        mtime = entry[6] if len(entry) > 6 else 0
        mtime_u32 = max(0, min(int(mtime), 0xFFFFFFFF))
        records.append(struct.pack('<QQQIIII', path_offset, shared[key], length, mode, mtime_u32, uid, gid))
        path_offset += len(name) + 1
    with archive_path.open('wb') as archive:
        archive.write(struct.pack('<8sQQ', b'ELFROOT3', len(names), pool_end))
        archive.writelines(records)
        archive.writelines(name + b'\0' for name in names)
        for offset, contents in data:
            archive.write(b'\0' * (offset - archive.tell()))
            if isinstance(contents, Copier):
                contents.copy(archive)
            else:
                archive.write(contents)
        archive.write(b'\0' * (data_offset - archive.tell()))


class Copier:
    """A host file's contents, read as the image is written."""

    def __init__(self, path):
        self.path = path

    def head(self):
        with self.path.open('rb') as source:
            return source.read(65536)

    def copy(self, archive):
        with self.path.open('rb') as source:
            shutil.copyfileobj(source, archive)


def pack_rootfs(root, archive_path, folders, hot=None):
    """Packs `folders` below `root` into an ELFROOT3 image (runtime/core/fs/imagefs.h).

    Directories, regular files and symbolic links keep their modes, and links stay links wherever
    they point. Hard links share one copy of their data. Files are root's unless the guest gave
    them an owner (their user.vmia.owner attribute).
    """
    entries = {}

    def add(path):
        status = path.lstat()
        name = os.fsencode('/' + path.relative_to(root).as_posix())
        mode, uid, gid = host_owner(path, status)
        mtime = max(0, min(int(status.st_mtime), 0xFFFFFFFF))
        if stat.S_ISLNK(status.st_mode):
            target = os.readlink(os.fsencode(path))
            entries[name] = mode, uid, gid, len(target), name, target, mtime
        elif stat.S_ISREG(status.st_mode) and path.resolve() != archive_path:
            entries[name] = mode, uid, gid, status.st_size, (status.st_dev, status.st_ino), Copier(path), mtime
        elif stat.S_ISDIR(status.st_mode):
            entries[name] = mode, uid, gid, 0, name, b'', mtime

    for folder in folders:
        top = root / folder
        if top != root:
            add(top)
        for directory, subdirectories, names in os.walk(top):
            for name in subdirectories + names:
                add(Path(directory, name))
    write_image(archive_path, entries, hot=hot)


def pack_rootfs_tar(tar_path, archive_path, hot=None):
    """Packs a tar archive (a rootfs, such as Alpine's minirootfs) into an ELFROOT3 image.

    Each file's mode, uid and gid are its header's. Directories, regular files, symbolic links and
    hard links are packed; other members (devices, FIFOs) are left out.
    """
    import tarfile
    entries = {}
    with tarfile.open(tar_path) as tar:
        members = tar.getmembers()
        regular = {}
        for member in members:
            relative = os.path.normpath(member.name.lstrip('/')).replace(os.sep, '/')
            if relative in ('.', '') or relative.startswith('../'):
                continue
            name = os.fsencode('/' + relative)
            mode = member.mode & 0o7777
            mtime = max(0, min(int(member.mtime), 0xFFFFFFFF))
            if member.isdir():
                entries[name] = 0o040000 | mode, member.uid, member.gid, 0, name, b'', mtime
            elif member.issym():
                target = os.fsencode(member.linkname)
                entries[name] = 0o120000 | mode, member.uid, member.gid, len(target), name, target, mtime
            elif member.isfile():
                contents = tar.extractfile(member).read()
                regular[relative] = name
                entries[name] = 0o100000 | mode, member.uid, member.gid, len(contents), name, contents, mtime
            elif member.islnk():
                source = os.path.normpath(member.linkname.lstrip('/')).replace(os.sep, '/')
                if source in regular:
                    first = entries[regular[source]]
                    entries[name] = 0o100000 | mode, member.uid, member.gid, first[3], first[4], first[5], mtime
    write_image(archive_path, entries, hot=hot)


def main():
    import argparse
    parser = argparse.ArgumentParser(description="Build an ELFROOT3 pack from a directory or rootfs tarball.")
    parser.add_argument("source", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    source, output = args.source.resolve(), args.output.resolve()
    if not source.exists() or not (source.is_dir() or source.is_file()):
        parser.error("source must be a directory or tarball")
    if source == output or (output.exists() and source.samefile(output)):
        parser.error("input and output must be different files")
    if source.is_dir():
        pack_rootfs(source, output, ['.'])
    else:
        pack_rootfs_tar(source, output)


if __name__ == '__main__':
    main()
