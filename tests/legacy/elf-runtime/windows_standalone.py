#!/usr/bin/env python3
"""Smoke-test the self-contained Windows VMIA executable."""

import argparse
from pathlib import Path
import posixpath
import re
import shlex
import shutil
import struct
import subprocess
import tempfile

from suite import CrossOver, clean_environment, expect, require, run


def check_embedded_rootfs(executable):
    data = executable.read_bytes()
    pe, = struct.unpack_from('<I', data, 0x3c)
    require(data[:2] == b'MZ' and data[pe:pe + 4] == b'PE\0\0', 'expected a PE executable')
    machine, count = struct.unpack_from('<HH', data, pe + 4)
    require(machine == 0x8664, 'expected an x86-64 executable')
    footer, base, length, kind, arch, reserved = struct.unpack_from('<8sQQIHH', data, len(data) - 32)
    if footer == b'VMIAFS1\0':
        require(base >= 64 and base + length == len(data) - 32 and kind == 2
                and arch == 62 and reserved == 0, 'invalid embedded Windows payload footer')
        check_rootfs_pack(data[base:base + length])
        return
    optional_size, = struct.unpack_from('<H', data, pe + 20)
    first = pe + 24 + optional_size
    for index in range(count):
        section = first + 40 * index
        if data[section:section + 8].rstrip(b'\0') != b'.vmia':
            continue
        size, _, _, offset = struct.unpack_from('<IIII', data, section + 8)
        check_rootfs_pack(data[offset:offset + size])
        return
    raise AssertionError('Alpine PE section is missing')


def check_rootfs_pack(pack):
    magic, records, _ = struct.unpack_from('<8sQQ', pack)
    require(magic in (b'ELFROOT1', b'ELFROOT2'), 'Alpine pack must be stored uncompressed')
    entries = {}
    for entry in range(records):
        name, start, size = struct.unpack_from('<QQQ', pack, 24 + 24 * entry)
        path = pack[name:pack.index(b'\0', name)]
        entries[path] = start, size
    def check_program(original):
        path = original
        for _ in range(41):
            prefix = b''
            for component in path.split(b'/')[1:]:
                prefix += b'/' + component
                if prefix not in entries:
                    continue
                start, size = entries[prefix]
                if magic == b'ELFROOT2' and size & (1 << 63):
                    size ^= 1 << 63
                    target = pack[start:start + size - 1] + path[len(prefix):]
                    path = posixpath.normpath(posixpath.join(posixpath.dirname(prefix), target))
                    break
                require(prefix == path and pack[start:start + 4] == b'\x7fELF',
                        f'expected raw ELF bytes for {path!r}')
                return
            else:
                raise AssertionError(f'missing bundled program {path!r}')
        raise AssertionError(f'link loop for {original!r}')

    for program in (b'/bin/sh', b'/lib/ld-musl-x86_64.so.1'):
        check_program(program)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('executable', type=Path)
    parser.add_argument('--crossover-wine', type=Path)
    parser.add_argument('--crossover-bottle')
    parser.add_argument('--install-tree', action='store_true',
                        help='install tree from the configured Alpine repositories and verify it after restart')
    parser.add_argument('--upgrade-repository',
                        help='upgrade from this signed Alpine repository and check the zlib link after restart')
    args = parser.parse_args()
    if bool(args.crossover_wine) != bool(args.crossover_bottle):
        parser.error('supply both CrossOver options')
    check_embedded_rootfs(args.executable)
    with tempfile.TemporaryDirectory(prefix='vmia win single ') as temporary:
        base = Path(temporary).resolve()
        directory = base / 'launch'
        directory.mkdir()
        state = base / 'vmia state'
        binary = directory / 'vmia.exe'
        shutil.copyfile(args.executable, binary)

        def invoke(arguments=(), payload=b''):
            if args.crossover_wine:
                launcher = CrossOver(args.crossover_wine, args.crossover_bottle, binary)
                command = launcher.command(arguments)
                windows_state = 'Z:' + str(state).replace('/', '\\')
                command[3:3] = ['--env', shlex.quote('VMIA_HOME=' + windows_state)]
                environment = clean_environment(WINEDEBUG='-all')
                # CrossOver may keep a capture pipe open after the launcher exits.
                with tempfile.TemporaryFile() as stdout, tempfile.TemporaryFile() as stderr:
                    result = subprocess.run(command, input=payload, stdout=stdout, stderr=stderr,
                                            cwd=directory, env=environment, timeout=90)
                    stdout.seek(0)
                    stderr.seek(0)
                    result.stdout, result.stderr = stdout.read(), stderr.read()
                    return result
            command = [binary, *arguments]
            environment = clean_environment(VMIA_HOME=str(state))
            return run(command, payload, cwd=directory, environment=environment, timeout=90)

        expect(invoke(payload=b'''set -e
pwd
test "$HOME" = /root
printf 'saved between launches\\n' > memo.txt
printf 'saved with a case-sensitive name\\n' > 'Case File.txt'
exit 23
'''), 23, b'/root\n')
        expect(invoke(payload=b'''set -e
cd /
cd "$HOME"
read -r saved < memo.txt
printf '%s\\n' "$saved"
'''), 0, b'saved between launches\n')
        saved = state / 'home' / 'memo.txt'
        require(saved.is_file() and saved.read_bytes() == b'saved between launches\n',
                'file was not written to the persistent Windows home')
        listing = invoke(['shell', 'ls', '-1'])
        expect(listing, 0)
        require(sorted(listing.stdout.splitlines()) == [b'Case File.txt', b'memo.txt'], listing.stdout)
        shell = invoke(payload=b'''set -e
printf 'shell pid %s\\n' "$$"
ls -1 | cat
printf 'pipe works\\n' | wc -c
seq 100000 | wc -l
status=0
false || status=$?
test "$status" -eq 1
(cd /; pwd)
pwd
top -b -n 1
''')
        expect(shell, 0)
        lines = shell.stdout.splitlines()
        shell_pid = re.fullmatch(rb'shell pid ([0-9]+)', lines[0]) if lines else None
        require(shell_pid and lines[1:7] == [b'Case File.txt', b'memo.txt', b'11', b'100000', b'/', b'/root'], shell.stdout)
        require(any(re.match(rb'^\s*' + shell_pid[1] + rb'\s', row) for row in lines[7:]), shell.stdout)
        require(any(re.search(rb'^\s*[0-9]+\s+' + shell_pid[1] + rb'\s+.*top -b -n 1', row) for row in lines[7:]), shell.stdout)
        release = invoke(['shell', '--', '/bin/cat', '/etc/alpine-release'])
        expect(release, 0)
        require(release.stdout.strip().count(b'.') >= 2, f'unexpected Alpine version: {release.stdout!r}')
        top = invoke(['shell', 'top', '-b', '-n', '1'])
        expect(top, 0)
        require(all(token in top.stdout for token in (b'Mem:', b'CPU:', b'PID', b'top -b -n 1')), top.stdout)
        require(not list((state / 'packages').iterdir()), 'startup wrote into the package overlay')
        expect(invoke(payload=b'''set -e
sh -c 'printf "child\\n"' 2>/dev/null
mkdir -p links/dir
printf 'nested\\n' > links/dir/value
ln -s dir links/relative
ln -s /root/links/relative/value links/absolute
ln -s absent links/dangling
ln -s loop links/loop
ln -s memo.txt move-me
mv move-me renamed-link
test ! -L move-me
test "$(readlink renamed-link)" = memo.txt
test "$(cat links/relative/value)" = nested
test "$(cat links/relative/../../memo.txt)" = 'saved between launches'
test -L links/dangling
test ! -e links/dangling
if cat links/loop >/dev/null 2>&1; then exit 1; fi
'''), 0, b'child\n')
        expect(invoke(payload=b'''set -e
test "$(readlink links/absolute)" = /root/links/relative/value
test "$(cat links/absolute)" = nested
test "$(readlink links/dangling)" = absent
test "$(readlink renamed-link)" = memo.txt
test "$(cat renamed-link)" = 'saved between launches'
rm renamed-link
test -f memo.txt
'''), 0, b'')
        if args.install_tree:
            expect(invoke(payload=b'if apk info -e tree; then exit 1; fi\n'), 0, b'')
            installed = invoke(payload=b'set -e\napk add tree\ntree --version\n')
            expect(installed, 0)
            require(b'Installing tree (' in installed.stdout and b'tree v' in installed.stdout
                    and b'ERROR:' not in installed.stderr and b'Read-only file system' not in installed.stderr,
                    (installed.stdout, installed.stderr))
            restarted = invoke(payload=b'''set -e
apk info -e tree
tree --version
tree -a /root
ls -1 /usr/bin | grep -x tree
ls -1 /usr/bin | grep -x awk
''')
            expect(restarted, 0)
            require(all(token in restarted.stdout for token in (b'tree\n', b'tree v', b'memo.txt', b'awk\n')),
                    restarted.stdout)
        if args.upgrade_repository:
            original = invoke(['shell', 'readlink', '/usr/lib/libz.so.1'])
            expect(original, 0)
            old_target = original.stdout.decode().strip()
            require(re.fullmatch(r'libz\.so\.\d+(\.\d+)+', old_target), original.stdout)
            expect(invoke(payload=f'''set -e
test -f /usr/lib/{old_target}
printf '%s\\n' {shlex.quote(args.upgrade_repository)} >/etc/apk/repositories
'''.encode()), 0)
            upgraded = invoke(['shell', 'apk', 'upgrade'])
            expect(upgraded, 0)
            require(b'ERROR:' not in upgraded.stdout + upgraded.stderr, (upgraded.stdout, upgraded.stderr))
            restarted = invoke(payload=f'''set -e
cd /usr/lib
target=$(readlink libz.so.1)
test -n "$target"
test "$target" != {old_target}
test -f "$target"
cmp libz.so.1 "$target"
test ! -e {old_target}
test ! -L {old_target}
if ls -1 | grep -Fx {old_target}; then exit 1; fi
cat /etc/alpine-release
printf 'libz.so.1 -> %s\\n' "$target"
'''.encode())
            expect(restarted, 0)
            print(restarted.stdout.decode().strip())
        require(list(directory.iterdir()) == [binary], 'expected only vmia.exe in the launch directory')
    print('Windows standalone: uncompressed Alpine, persistent home, symbolic links, shell children, pipelines, and instance top passed')
    if args.install_tree:
        print('Windows standalone: apk add tree, package database and installed command survived restart')
    if args.upgrade_repository:
        print('Windows standalone: apk upgrade succeeded and the replaced zlib file stayed absent after restart')


if __name__ == '__main__':
    main()
