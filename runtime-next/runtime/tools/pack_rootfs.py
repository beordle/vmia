#!/usr/bin/env python3
"""Packs a directory or a tar archive into an ELFROOT3 rootfs image (runtime/core/fs/imagefs.h).

pack_rootfs and pack_rootfs_tar are imported by tests/windows/fixtures.py, tools/wine_smoke.sh and
tests/migrate/run.sh; cli/images.c writes the same format.
"""

import os
from pathlib import Path
import shutil
import stat
import struct


OWNER_XATTR = 'user.vmia.owner'  # runtime/core/fd/owner.h


def host_owner(path, status):
    """The guest owner of a host file: what the guest recorded (runtime/core/fd/owner.h), else root.

    Returns (mode, uid, gid), the mode with the record's permission bits.
    """
    try:
        record = os.getxattr(path, OWNER_XATTR, follow_symlinks=False)
    except (AttributeError, OSError):
        return status.st_mode, 0, 0
    if len(record) != 16 or record[0] != 1:
        return status.st_mode, 0, 0
    uid, gid, bits = struct.unpack_from('<III', record, 4)
    mode = (status.st_mode & ~0o7777) | (bits & 0o7777) if record[1] & 1 else status.st_mode | (bits & 0o7000)
    return mode, uid, gid


def write_image(archive_path, entries):
    """Writes an ELFROOT3 image (runtime/core/fs/imagefs.h) of `entries`.

    `entries` maps a guest path (bytes) to (mode, uid, gid, length, data key, data): `data` is
    bytes, or a function that writes the contents to a file; entries with the same data key share
    one copy.
    """
    names = sorted(entries)
    path_offset = 24 + 40 * len(names)
    pool_end = path_offset + sum(len(name) + 1 for name in names)
    data_offset = pool_end
    records, data, shared = [], [], {}
    for name in names:
        mode, uid, gid, length, key, contents = entries[name]
        if key not in shared:
            shared[key] = data_offset
            data.append(contents)
            data_offset += length
        records.append(struct.pack('<QQQIIII', path_offset, shared[key], length, mode, 0, uid, gid))
        path_offset += len(name) + 1
    with archive_path.open('wb') as archive:
        archive.write(struct.pack('<8sQQ', b'ELFROOT3', len(names), pool_end))
        archive.writelines(records)
        archive.writelines(name + b'\0' for name in names)
        for contents in data:
            if callable(contents):
                contents(archive)
            else:
                archive.write(contents)


def pack_rootfs(root, archive_path, folders):
    """Packs `folders` below `root` into an ELFROOT3 image (runtime/core/fs/imagefs.h).

    Directories, regular files and symbolic links keep their modes, and links stay links wherever
    they point. Hard links share one copy of their data. Files are root's unless the guest gave
    them an owner (their user.vmia.owner attribute).
    """
    entries = {}

    def copier(path):
        def copy(archive):
            with path.open('rb') as source:
                shutil.copyfileobj(source, archive)
        return copy

    def add(path):
        status = path.lstat()
        name = os.fsencode('/' + path.relative_to(root).as_posix())
        mode, uid, gid = host_owner(path, status)
        if stat.S_ISLNK(status.st_mode):
            target = os.readlink(os.fsencode(path))
            entries[name] = mode, uid, gid, len(target), name, target
        elif stat.S_ISREG(status.st_mode) and path.resolve() != archive_path:
            entries[name] = mode, uid, gid, status.st_size, (status.st_dev, status.st_ino), copier(path)
        elif stat.S_ISDIR(status.st_mode):
            entries[name] = mode, uid, gid, 0, name, b''

    for folder in folders:
        top = root / folder
        if top != root:
            add(top)
        for directory, subdirectories, names in os.walk(top):
            for name in subdirectories + names:
                add(Path(directory, name))
    write_image(archive_path, entries)


def pack_rootfs_tar(tar_path, archive_path):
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
            if member.isdir():
                entries[name] = 0o040000 | mode, member.uid, member.gid, 0, name, b''
            elif member.issym():
                target = os.fsencode(member.linkname)
                entries[name] = 0o120000 | mode, member.uid, member.gid, len(target), name, target
            elif member.isfile():
                contents = tar.extractfile(member).read()
                regular[relative] = name
                entries[name] = 0o100000 | mode, member.uid, member.gid, len(contents), name, contents
            elif member.islnk():
                source = os.path.normpath(member.linkname.lstrip('/')).replace(os.sep, '/')
                if source in regular:
                    first = entries[regular[source]]
                    entries[name] = 0o100000 | mode, member.uid, member.gid, first[3], first[4], first[5]
    write_image(archive_path, entries)
