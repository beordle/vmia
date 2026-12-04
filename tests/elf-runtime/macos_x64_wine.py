#!/usr/bin/env python3
"""Check the macOS VMIA x64 launcher with Alpine's x86-64 Wine."""

import argparse
import os
from pathlib import Path
import struct
import subprocess
import tempfile


CMD = '/usr/lib/wine/x86_64-windows/cmd.exe'
EXEC = """exec /usr/bin/env VMIA_EXEC_TEST=passed /bin/sh -c '
    test "$$" = "$1" &&
    test "$VMIA_EXEC_TEST" = passed &&
    test "$2" = "argument with spaces" &&
    exec /usr/bin/readlink /proc/self/exe
' sh "$$" "argument with spaces" """


def check_cmd_architecture(rootfs):
    with (rootfs / CMD.lstrip('/')).open('rb') as executable:
        header = executable.read(64)
        if len(header) == 64 and header.startswith(b'MZ'):
            executable.seek(struct.unpack_from('<I', header, 0x3c)[0])
            pe = executable.read(26)
            if pe[:6] == b'PE\0\0\x64\x86' and pe[24:26] == b'\x0b\x02':
                return
    raise AssertionError(f'{CMD} must be an x86-64 PE32+ executable')


def run_guest(base_command, environment, *arguments):
    # CrossOver can keep the inherited output descriptors open after the guest exits.
    with tempfile.TemporaryFile() as stdout, tempfile.TemporaryFile() as stderr:
        result = subprocess.run([*base_command, *arguments], stdin=subprocess.DEVNULL,
                                stdout=stdout, stderr=stderr, env=environment, timeout=90)
        stdout.seek(0)
        stderr.seek(0)
        output = stdout.read().decode(errors='replace').strip()
        errors = stderr.read().decode(errors='replace').strip()
    if result.returncode:
        raise AssertionError(f'{arguments!r} exited with status {result.returncode}\n{output}\n{errors}')
    return output


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('vmia', type=Path, help='macOS VMIA launcher built from this checkout')
    parser.add_argument('rootfs', type=Path, help='Alpine x86-64 rootfs with Wine installed')
    parser.add_argument('--check', choices=('proc', 'exec', 'cmd', 'all'), default='all')
    args = parser.parse_args()
    rootfs = args.rootfs.resolve(strict=True)
    if args.check in ('cmd', 'all'):
        check_cmd_architecture(rootfs)
    command = [str(args.vmia.resolve(strict=True)), 'run', '--platform', 'linux/amd64', str(rootfs)]
    repo = Path(__file__).resolve().parents[2]
    with tempfile.TemporaryDirectory(prefix='vmia-macos-x64-') as state:
        environment = dict(os.environ, VMIA_HOME=state, VMIA_REPO=str(repo))
        if args.check in ('proc', 'all'):
            for applet in ('readlink', 'realpath'):
                output = run_guest(command, environment, f'/usr/bin/{applet}', '/proc/self/exe')
                if output.splitlines()[-1:] != ['/bin/busybox']:
                    raise AssertionError(f'{applet} /proc/self/exe returned {output!r}')
            run_guest(command, environment, '/bin/busybox', 'test', '-f', '/proc/self/exe')
            version = run_guest(command, environment, 'wine64', '--version')
            if not version.startswith('wine-'):
                raise AssertionError(f'unexpected Wine version {version!r}')
            print(f'macOS x64 /proc/self/exe and Wine loader passed ({version})', flush=True)
        if args.check in ('exec', 'all'):
            output = run_guest(command, environment, '/bin/sh', '-c', EXEC)
            if output.splitlines()[-1:] != ['/bin/busybox']:
                raise AssertionError(f'execve chain returned {output!r}')
            print('macOS x64 execve preserved PID, arguments and environment', flush=True)
        if args.check in ('cmd', 'all'):
            version = run_guest(command, environment, 'wine64', CMD, '/c', 'ver')
            if 'Microsoft Windows' not in version:
                raise AssertionError(f'cmd.exe /c ver returned {version!r}')
            print(f'macOS x64 Wine ran cmd.exe ({version})')


if __name__ == '__main__':
    main()
