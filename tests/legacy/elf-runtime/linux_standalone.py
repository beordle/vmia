#!/usr/bin/env python3
"""Exercise the Linux user-mode backend against an embedded Alpine archive."""

import argparse
import hashlib
import io
import ipaddress
import os
from pathlib import Path

from vfs_whiteouts import add_fixture, check_vfs_whiteouts
import shlex
import shutil
import struct
import subprocess
import tarfile
import tempfile


def require(condition, message):
    if not condition:
        raise AssertionError(message)


def run(command, *, payload=b'', env=None, status=0):
    result = subprocess.run(command, input=payload, env=env, capture_output=True, timeout=90)
    require(result.returncode == status, (command, result.returncode, result.stdout, result.stderr))
    return result.stdout, result.stderr


def check_bundle(executable, template, archive):
    blob = executable.read_bytes()
    magic, base, length, kind, machine, reserved = struct.unpack_from('<8sQQIHH', blob, len(blob) - 32)
    require(magic == b'VMIAFS1\0' and kind == 1 and reserved == 0, 'invalid rootfs footer')
    require(base == template.stat().st_size and length == archive.stat().st_size,
            'compile should replace the previous payload')
    require(blob[:4] == b'\x7fELF' and machine == struct.unpack_from('<H', blob, 18)[0],
            'expected an ELF with a matching guest architecture')
    require(blob[base:base + length] == archive.read_bytes(), 'expected raw, uncompressed tar bytes')


def apk_inventory(data):
    packages = {}
    for block in data.decode().split('\n\n'):
        directory = ''
        name = version = None
        files = set()
        for line in block.splitlines():
            key, _, value = line.partition(':')
            if key == 'P':
                name = value
            elif key == 'V':
                version = value
            elif key == 'F':
                directory = value
            elif key == 'R':
                files.add('/' + '/'.join(filter(None, (directory, value))))
        if name:
            packages[name] = version, files
    return packages


def check_tree_removed(shell, packages):
    # The BusyBox trigger may install its own tree applet after the standalone
    # executable is removed. Check the package record and the link's target.
    stdout, stderr = shell(b'''set -e
if apk info -e tree; then exit 1; fi
if test -e /usr/bin/tree || test -L /usr/bin/tree; then
    readlink /usr/bin/tree
fi
''')
    if stdout:
        link = packages / 'usr/bin/tree'
        require(stdout == b'/bin/busybox\n' and link.is_symlink() and
                str(link.readlink()) == '/bin/busybox', (stdout, stderr))


def check_package_upgrade(shell, rootfs, packages):
    stdout, stderr = shell(b'set -e\napk del tree\n')
    require(b'Purging tree (' in stdout and b'ERROR:' not in stderr, (stdout, stderr))
    check_tree_removed(shell, packages)
    # Deleting the trigger's new symlink must hide any identical archived link.
    shell(b'set -e\nrm -f /usr/bin/tree\n')
    shell(b'set -e\ntest ! -e /usr/bin/tree\ntest ! -L /usr/bin/tree\n')
    with tarfile.open(rootfs) as archive:
        members = {entry.name.lstrip('./'): entry for entry in archive}
        old_db = apk_inventory(archive.extractfile(members['lib/apk/db/installed']).read())
        original_busybox = hashlib.sha256(archive.extractfile(members['bin/busybox']).read()).hexdigest()
    stdout, stderr = shell(b'set -e\napk upgrade\n')
    require(b'Upgrading' in stdout and b'ERROR:' not in stderr, (stdout, stderr))
    new_db = apk_inventory((packages / 'lib/apk/db/installed').read_bytes())
    require('tree' not in new_db, 'upgrade restored the deleted package record')
    check_tree_removed(shell, packages)
    require(new_db['busybox'][0] != old_db['busybox'][0], 'BusyBox was not upgraded')
    old_zlib = old_db['zlib'][1]
    new_zlib = new_db['zlib'][1]
    removed = sorted(path for path in old_zlib - new_zlib if path[1:] in members)
    require(removed, 'the upgrade did not remove an embedded zlib file')
    for path in removed:
        name = shlex.quote(Path(path).name)
        quoted = shlex.quote(path)
        shell(f'''set -e
test ! -e {quoted}
test ! -L {quoted}
if ls -A /usr/lib | grep -Fxq {name}; then exit 1; fi
test -f /usr/lib/libz.so.1
'''.encode())
    stdout, stderr = shell(b'''set -e
test "$(cat memo.txt)" = saved
cat /etc/alpine-release
sha256sum /bin/busybox
busybox | head -1
''')
    release, busybox_hash, banner = stdout.splitlines()
    require(release.decode() == new_db['alpine-release'][0].rsplit('-r', 1)[0], (stdout, stderr))
    new_busybox = hashlib.sha256((packages / 'bin/busybox').read_bytes()).hexdigest()
    require(busybox_hash.split()[0].decode() == new_busybox != original_busybox, (stdout, stderr))
    require(b'BusyBox' in banner, (stdout, stderr))



def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('template', type=Path)
    parser.add_argument('rootfs', type=Path)
    parser.add_argument('--install-tree', action='store_true', help='run the package persistence acceptance check using Alpine mirrors')
    parser.add_argument('--upgrade', action='store_true', help='remove tree and upgrade the embedded Alpine release')
    parser.add_argument('--nameserver', type=ipaddress.ip_address,
                        help='DNS server for the installer when the test host has no resolv.conf')
    args = parser.parse_args()
    if (args.nameserver or args.upgrade) and not args.install_tree:
        parser.error('--nameserver and --upgrade require --install-tree')
    template = args.template.resolve()
    rootfs = args.rootfs.resolve()

    with tempfile.TemporaryDirectory(prefix='vmia linux single ') as temporary:
        base = Path(temporary).resolve()
        launch = base / 'launch'
        launch.mkdir()
        state = base / 'state'
        env = dict(os.environ, VMIA_HOME=str(state))
        executable = launch / 'vmia'
        run([template, 'compile', '--rootfs', rootfs, '-o', executable])
        check_bundle(executable, template, rootfs)

        def shell(payload):
            return run([executable], payload=payload, env=env)

        with tarfile.open(rootfs) as archive:
            release_entry = next(entry for entry in archive if entry.name.lstrip('./') == 'etc/alpine-release')
            release = archive.extractfile(release_entry).read().strip()
        stdout, stderr = shell(b'set -e\npwd\ncat /etc/alpine-release\nprintf hello | wc -c\n')
        lines = stdout.splitlines()
        require(lines == [b'/root', release, b'5'], (stdout, stderr))
        stdout, stderr = run([executable, 'shell', 'sh', '-ec',
                              'ls /bin >/dev/null; test -L /bin/sh; cat /etc/alpine-release; '
                              'printf guest >/tmp/vmia-guest-only; cat /tmp/vmia-guest-only; exit 42'],
                             env=dict(env, ELFRUN_TRACE='fs,proc'), status=42)
        require(stdout == release + b'\nguest', (stdout, stderr))
        require(b'[trace:fs] openat(' in stderr and b'[trace:proc] execve(' in stderr,
                'guest system calls did not reach the shared Linux ABI dispatch')
        require(sorted(path.name for path in launch.iterdir()) == ['vmia'], 'expected the original ELF only')
        require(not state.exists(), 'the Linux runtime created host state during a package-only run')

        shell(b'set -e\nprintf "saved\\n" > memo.txt\n')
        stdout, stderr = shell(b'set -e\ncat memo.txt\n')
        require(stdout == b'saved\n', (stdout, stderr))
        require((state / 'home/memo.txt').read_bytes() == b'saved\n', 'home file did not persist')
        require(not (state / 'packages').exists(), 'writing home data created a package layer')

        if args.install_tree:
            if args.nameserver:
                shell(f'printf "nameserver %s\\n" {args.nameserver} >/etc/resolv.conf\n'.encode())
            stdout, stderr = shell(b'''set -e
if apk info -e tree; then exit 1; fi
apk add tree
tree --version
''')
            require(b'Installing tree (' in stdout and b'tree v' in stdout and b'ERROR:' not in stderr,
                    (stdout, stderr))
            stdout, stderr = shell(b'''set -e
test "$(cat memo.txt)" = saved
apk info -e tree
tree --version
tree /root
ls /usr/bin | grep -x tree
''')
            require(all(part in stdout for part in (b'tree\n', b'tree v', b'memo.txt')), (stdout, stderr))
            stdout, stderr = run([executable, 'shell', 'tree', '--version'], env=env)
            require(b'tree v' in stdout, (stdout, stderr))
            packages = state / 'packages'
            require((packages / 'usr/bin/tree').is_file(), 'tree did not persist in the package layer')
            require(b'P:tree\n' in (packages / 'lib/apk/db/installed').read_bytes(), 'missing persisted package record')
            require(not (packages / 'bin/busybox').exists(), 'the original BusyBox executable was copied out')
            if args.upgrade:
                check_package_upgrade(shell, rootfs, packages)

        updated_archive = base / 'updated.tar'
        shutil.copyfile(rootfs, updated_archive)
        with tarfile.open(updated_archive, 'a', format=tarfile.USTAR_FORMAT) as tar:
            marker = b'new rootfs\n'
            entry = tarfile.TarInfo('etc/vmia-payload-test')
            entry.size = len(marker)
            tar.addfile(entry, io.BytesIO(marker))
            add_fixture(tar)
        updated = base / 'vmia-updated'
        run([executable, 'compile', '--rootfs', updated_archive, '-o', updated])
        check_bundle(updated, template, updated_archive)
        stdout, _ = run([updated, 'shell', 'cat', '/etc/vmia-payload-test'], env=env)
        require(stdout == marker, stdout)
        check_vfs_whiteouts(lambda script: run([updated, 'shell', 'sh', '-ec', script],
                                               env=dict(env, VMIA_HOME=str(base / 'whiteout-state'))))
        check_bundle(executable, template, rootfs)

        copied_payload = base / 'vmia-recompiled'
        run([executable, 'compile', '--rootfs', updated, '-o', copied_payload])
        require(copied_payload.read_bytes() == updated.read_bytes(), 'bundled payload could not be reused')
        run([executable, 'compile', '--rootfs', updated_archive, '-o', executable], status=1)
        check_bundle(executable, template, rootfs)

    print('Linux standalone: package-backed BusyBox, shared syscall dispatch, persistent home, and payload reuse passed')
    print('Linux standalone: persistent VFS deletion, replacement and directory enumeration passed')
    if args.install_tree:
        print('Linux standalone: apk add tree, package database and command survived restart')
    if args.upgrade:
        print('Linux standalone: apk del tree and apk upgrade stayed correct after restart')


if __name__ == '__main__':
    main()
