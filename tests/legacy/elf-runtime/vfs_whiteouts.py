#!/usr/bin/env python3
"""Build an Alpine whiteout fixture and run identical relaunch checks on each host."""

import argparse
import io
from pathlib import Path
import shlex
import shutil
import tarfile

from suite import CrossOver, clean_environment, expect, run


def add_fixture(archive):
    for directory in ('etc/vmia-vfs-test', 'etc/vmia-vfs-test/subdir', 'etc/vmia-vfs-test/target-dir'):
        entry = tarfile.TarInfo(directory)
        entry.type = tarfile.DIRTYPE
        entry.mode = 0o755
        archive.addfile(entry)
    for name in ('removed', 'replaced', 'moved', 'subdir/child'):
        entry = tarfile.TarInfo('etc/vmia-vfs-test/' + name)
        data = name.encode()
        entry.size = len(data)
        archive.addfile(entry, io.BytesIO(data))

def check_vfs_whiteouts(shell):
    shell('''rm /etc/vmia-vfs-test/removed
if rmdir /etc/vmia-vfs-test/subdir; then exit 1; fi
rm /etc/vmia-vfs-test/subdir/child
rmdir /etc/vmia-vfs-test/subdir
mkdir /etc/vmia-vfs-test/subdir
mv /etc/vmia-vfs-test/moved /etc/vmia-vfs-test/replaced
mkdir /etc/vmia-vfs-test/source-dir
printf new > /etc/vmia-vfs-test/source-dir/new-file
mv -T /etc/vmia-vfs-test/source-dir /etc/vmia-vfs-test/target-dir
''')
    shell('''test ! -e /etc/vmia-vfs-test/removed
test ! -e /etc/vmia-vfs-test/moved
test "$(cat /etc/vmia-vfs-test/replaced)" = moved
test -z "$(ls -A /etc/vmia-vfs-test/subdir)"
test "$(cat /etc/vmia-vfs-test/target-dir/new-file)" = new
test "$(ls -A /etc/vmia-vfs-test)" = "$(printf "replaced\\nsubdir\\ntarget-dir")"
rm -r /etc/vmia-vfs-test/target-dir
rm /etc/vmia-vfs-test/replaced
printf recreated > /etc/vmia-vfs-test/removed
rm /etc/vmia-vfs-test/removed
''')
    shell('''test ! -e /etc/vmia-vfs-test/replaced
test ! -e /etc/vmia-vfs-test/removed
test ! -e /etc/vmia-vfs-test/target-dir
test "$(ls -A /etc/vmia-vfs-test)" = subdir
''')



def main():
    parser = argparse.ArgumentParser(description=__doc__)
    tasks = parser.add_subparsers(dest='task', required=True)
    fixture = tasks.add_parser('fixture')
    fixture.add_argument('rootfs', type=Path)
    fixture.add_argument('output', type=Path)
    check = tasks.add_parser('check')
    check.add_argument('executable', type=Path)
    check.add_argument('--state', type=Path, required=True,
                       help='isolated VMIA_HOME; stage the fixture at desktop/rootfs for macOS standalone')
    check.add_argument('--crossover-wine', type=Path)
    check.add_argument('--crossover-bottle')
    args = parser.parse_args()
    if args.task == 'fixture':
        shutil.copyfile(args.rootfs, args.output)
        with tarfile.open(args.output, 'a', format=tarfile.USTAR_FORMAT) as archive:
            add_fixture(archive)
        return
    if bool(args.crossover_wine) != bool(args.crossover_bottle):
        parser.error('supply both CrossOver options')
    executable = args.executable.resolve()
    state = args.state.resolve()

    def shell(script):
        arguments = ['shell', 'sh', '-ec', script]
        if args.crossover_wine:
            command = CrossOver(args.crossover_wine, args.crossover_bottle, executable).command(arguments)
            windows_state = 'Z:' + str(state).replace('/', chr(92))
            command[3:3] = ['--env', shlex.quote('VMIA_HOME=' + windows_state)]
            environment = clean_environment(WINEDEBUG='-all')
        else:
            command = [executable, *arguments]
            environment = clean_environment(VMIA_HOME=str(state))
        expect(run(command, b'', cwd=executable.parent, environment=environment, timeout=90), 0)

    check_vfs_whiteouts(shell)
    print('Persistent VFS deletion, replacement and directory enumeration passed')


if __name__ == '__main__':
    main()
