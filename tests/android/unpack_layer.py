#!/usr/bin/env python3
"""Unpack an OCI image layer (a gzip tar) into a directory vmia can use as an Android root.

Usage: python3 -I tests/android/unpack_layer.py LAYER.tar.gz DIR

Symbolic links are kept as links, with their targets as written: Android's targets are absolute
and only make sense inside the guest's root. A member whose name leaves DIR is refused. Owners,
groups and set-ID bits the host directory cannot hold for the guest are written as vmia's owner
record (user.vmia.owner, runtime/core/fd/owner.h; refactor/15-credentials.md), so for example
/system/bin/logd keeps 1036:1036 whoever runs the unpack. Links carry no record: Linux keeps no
user attributes on them, and the guest's lstat of a link shows root, as vmia's host files do.

A file's capabilities (the tar header SCHILY.xattr.security.capability: surfaceflinger's
CAP_SYS_NICE, run-as's CAP_SETUID and CAP_SETGID) go into the same record, version 3 (runtime/core/fd/
owner.c, kernel_owner_encode; refactor/15-credentials.md, section 28), which the guest sees as
security.capability and execve honors with --allow-setuid. The host's own security.capability is
never written: they are the guest's capabilities, not the host's.
"""
import os
import struct
import sys
import tarfile

OWNER_XATTR = 'user.vmia.owner'
CAPS_HEADER = 'SCHILY.xattr.security.capability'
FULL_MODE = 1


def owner_record(uid, gid, mode, caps=None):
    # Version 1, every permission bit in the record (KERNEL_OWNER_FULL_MODE); version 3 with the
    # file's capabilities (a revision 2 or 3 value, 20 or 24 bytes): no marker type, no directory
    # flags, the value's length, then the value in 24 bytes.
    if not caps:
        return struct.pack('<BBHIII', 1, FULL_MODE, 0, uid, gid, mode & 0o7777)
    if len(caps) not in (20, 24):
        raise ValueError(f'security.capability of {len(caps)} bytes')
    return struct.pack('<BBHIIIIBxxxI24s', 3, FULL_MODE, 0, uid, gid, mode & 0o7777, 0, 0, len(caps), caps)


def safe_name(name):
    parts = [p for p in name.split('/') if p not in ('', '.')]
    if any(p == '..' for p in parts):
        raise ValueError(f'member leaves the root: {name!r}')
    return '/'.join(parts)


def main():
    if len(sys.argv) != 3:
        print(__doc__.strip().splitlines()[2], file=sys.stderr)
        return 2
    layer, root = sys.argv[1], os.path.abspath(sys.argv[2])
    os.makedirs(root, exist_ok=True)
    records = []
    with tarfile.open(layer, 'r:*') as tar:
        for member in tar:
            name = safe_name(member.name)
            if not name:
                continue
            path = os.path.join(root, name)
            if os.path.basename(name).startswith('.wh.'):
                raise ValueError(f'whiteouts need the layers below: {member.name!r}')
            if member.issym():
                if os.path.lexists(path):
                    os.unlink(path)
                os.symlink(member.linkname, path)
                continue
            if member.islnk():
                target = os.path.join(root, safe_name(member.linkname))
                if os.path.lexists(path):
                    os.unlink(path)
                os.link(target, path)
                continue
            if member.isdir():
                os.makedirs(path, exist_ok=True)
            elif member.isreg():
                os.makedirs(os.path.dirname(path), exist_ok=True)
                with tar.extractfile(member) as src, open(path, 'wb') as dst:
                    while chunk := src.read(1 << 20):
                        dst.write(chunk)
            else:
                # Device nodes and FIFOs: the guest's /dev is vmia's devfs.
                print(f'skipped {member.name} (type {member.type!r})', file=sys.stderr)
                continue
            caps = member.pax_headers.get(CAPS_HEADER) if member.isreg() else None
            # tarfile gives a header's bytes as text, the bytes that are not UTF-8 escaped.
            caps = caps.encode('utf-8', 'surrogateescape') if caps is not None else None
            records.append((path, member.uid, member.gid, member.mode, member.mtime, caps))
    # Directories last-to-first, so writing a child does not disturb a parent's times.
    for path, uid, gid, mode, mtime, caps in reversed(records):
        os.chmod(path, (mode & 0o777) | 0o200 | (0o100 if os.path.isdir(path) else 0))
        if caps or uid or gid or mode & 0o7000 or (mode & 0o777) != (os.lstat(path).st_mode & 0o777):
            os.setxattr(path, OWNER_XATTR, owner_record(uid, gid, mode, caps))
        os.utime(path, (mtime, mtime))
    return 0


if __name__ == '__main__':
    sys.exit(main())
